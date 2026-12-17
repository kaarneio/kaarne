// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"

#include "kaarne/Orchestrator/AgentHostClient.hpp" // The host backend spawn() selects
#include "kaarne/Orchestrator/HarnessRegistry.hpp" // HarnessRecipe::spool_delimiter

#include "kaarne/Orchestrator/SessionHarness.hpp" // interrupt() protocol adapter (request frame, ids, reply parsing)
#include "kaarne/Orchestrator/EnvironmentSnapshot.hpp" // The one startup snapshot spawn() builds its child's block from
#include "kaarne/Orchestrator/ProcessSeam.hpp" // The test-only FakeProcess spawn hook
#include "kaarne/Orchestrator/StopPolicy.hpp" // The portable never-stop image lists
#include "kaarne/Platform/Environment.hpp" // parse_env_entry -- the inherited KAARNE_* rewrite
#include "kaarne/Platform/Paths.hpp" // self_exe -- interrupt_helper_path's sibling lookup
#include "kaarne/Brand.hpp" // The interrupt helper's one file name, resolve_program_file
#include "kaarne/Env.hpp" // getenv_string -- the KAARNE_SPAWN_ENV_GUARD override read
#include "kaarne/LogPath.hpp" // write_process_log's own shared root resolver
#include "kaarne/AsyncLog.hpp" // helper-child lifecycle counters
#include "kaarne/Storage/LockTrace.hpp" // wait()'s own slow-io span
#include "kaarne/Orchestrator/RootsConfig.hpp" // kaarne_home_dir -- KILL-HOST-GUARD's daemon-process.json read

#include <nlohmann/json.hpp> // daemon-process.json (PRIVATE link, never in the header)

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <TlHelp32.h> // CreateToolhelp32Snapshot/Process32*W -- kill()'s own descendant-tree walk

#include "kaarne/Platform/win32/ChildStdio.hpp" // spawn()'s inherit-only handle list
#else
#include "kaarne/Platform/ChildProcess.hpp" // The POSIX arm's spawn/pipes/reader/containment
#endif
#include "kaarne/Platform/ProcessTable.hpp" // identity + the identity-guarded signal;: both OSes (SharedServerAncestry)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <cwchar>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
// <unordered_map> above is now also used by kill_descendant_tree's own
// trusted-descendant tracking (this file, below), not just its pre-existing
// callers elsewhere in this TU.

namespace kaarne::Orchestrator
{
    namespace
    {
        // The environment an agent child never inherits from this process: its HTTP-serving config, and
        // the generic PORT= / HOST= a launcher may export --
        // scripts/dev/run-live-server.bat exported PORT=8779, every agent session inherited it, and a scratch script's
        // ${PORT:-<scratch>} then aimed `kaarne.exe --stop` at the production daemon. ONE list for both spawn arms.
        constexpr std::string_view kScrubbedAgentEnvPrefixes[] = {
            "KAARNE_HTTP_PORT=", "KAARNE_HTTP_BIND=", "KAARNE_WEB_ROOT=", "PORT=", "HOST="};

        // `prefix` is ASCII; Windows names compare case-insensitively, POSIX names exactly.
        template <typename Char>
        [[nodiscard]] bool env_entry_has_prefix(std::basic_string_view<Char> entry, std::string_view prefix)
        {
            if (entry.size() < prefix.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < prefix.size(); ++i)
            {
                const auto c = static_cast<unsigned long>(entry[i]);
                const auto want = static_cast<unsigned char>(prefix[i]);
#ifdef _WIN32
                const auto upper = c < 128 ? static_cast<unsigned long>(std::toupper(static_cast<int>(c))) : c;
                if (upper != static_cast<unsigned long>(std::toupper(want)))
#else
                if (c != want)
#endif
                {
                    return false;
                }
            }
            return true;
        }

        template <typename Char>
        [[nodiscard]] bool is_scrubbed_agent_env_entry_of(std::basic_string_view<Char> entry)
        {
            return std::any_of(std::begin(kScrubbedAgentEnvPrefixes), std::end(kScrubbedAgentEnvPrefixes),
                [&](std::string_view prefix) { return env_entry_has_prefix(entry, prefix); });
        }

        // The spawn / spawn env / pipe-closed / exited lines of short-lived
        // helper children were 97 % of server.log (run_git alone). A child
        // whose program is git or sccache is a helper: its lifecycle is
        // counted (AsyncLog::count_helper_lifecycle, one line per minute)
        // instead of logged. Agent sessions, build jobs and every other
        // child keep their lines. Decided from the program actually run,
        // never from the free-text log label.
        [[nodiscard]] bool is_short_lived_helper(std::string_view command_line)
        {
            const std::size_t at = command_line.find_first_not_of(" \t");
            if (at == std::string_view::npos)
            {
                return false;
            }
            std::string_view program;
            if (command_line[at] == '"')
            {
                const std::size_t close = command_line.find('"', at + 1);
                program = command_line.substr(at + 1, close == std::string_view::npos ? std::string_view::npos : close - at - 1);
            }
            else
            {
                const std::size_t end = command_line.find_first_of(" \t", at);
                program = command_line.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at);
            }
            if (const std::size_t slash = program.find_last_of("/\\"); slash != std::string_view::npos)
            {
                program.remove_prefix(slash + 1);
            }
            std::string name(program);
            std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (name.size() > 4 && name.ends_with(".exe"))
            {
                name.resize(name.size() - 4);
            }
            return name == "git" || name == "sccache";
        }
    } // namespace

    // See this function's own ProcessSupervisor.hpp header
    // comment. Platform-independent on purpose: pure logic over a snapshot,
    // unit-tested directly with the exact production geometry.
    std::vector<long long> walk_descendants_by_lineage(const std::vector<ProcessTreeEntry>& snapshot, long long root_pid,
        unsigned long long root_creation_time,
        const std::function<std::optional<unsigned long long>(long long pid)>& creation_time_of)
    {
        std::vector<long long> descendants;
        std::unordered_set<long long> visited{root_pid};
        std::vector<std::pair<long long, unsigned long long>> frontier{{root_pid, root_creation_time}};
        while (!frontier.empty())
        {
            std::vector<std::pair<long long, unsigned long long>> next_frontier;
            for (const auto& [parent_pid, parent_creation_time] : frontier)
            {
                for (const auto& entry : snapshot)
                {
                    if (entry.parent_pid != parent_pid || visited.contains(entry.pid))
                    {
                        continue;
                    }
                    // Lineage proof: a real child was created at or after
                    // its parent (>=, not >: both can land in the same
                    // FILETIME tick). Older means the recorded ppid is
                    // stale -- its parent died and the pid now names this
                    // newer process. Unknown (exited, or no access) is not
                    // provable, so neither it nor its subtree is walked.
                    const auto child_creation_time = creation_time_of(entry.pid);
                    if (!child_creation_time || *child_creation_time < parent_creation_time)
                    {
                        continue;
                    }
                    visited.insert(entry.pid);
                    if (!entry.is_console_host)
                    {
                        descendants.push_back(entry.pid);
                    }
                    next_frontier.emplace_back(entry.pid, *child_creation_time);
                }
            }
            frontier = std::move(next_frontier);
        }
        return descendants;
    }

    // See this function's own ProcessSupervisor.hpp header comment.
    std::optional<long long> shared_server_ancestor(long long pid, unsigned long long start_token,
        const std::function<std::optional<AncestryEntry>(long long pid)>& entry_of)
    {
        if (pid <= 0 || start_token == 0)
        {
            return std::nullopt;
        }
        auto current = entry_of(pid);
        if (!current || (current->start_token != 0 && current->start_token != start_token))
        {
            return std::nullopt; // not in the table, or the row names another process (pid reused)
        }
        long long child_pid = pid;
        unsigned long long child_token = start_token;
        for (int hop = 0; hop < kMaxSharedServerAncestorHops; ++hop)
        {
            const long long parent_pid = current->parent_pid;
            if (parent_pid <= 0 || parent_pid == child_pid)
            {
                return std::nullopt;
            }
            auto parent = entry_of(parent_pid);
            // Lineage proof, as walk_descendants_by_lineage: a real parent is
            // alive (token known) and started at or before its child.
            if (!parent || parent->start_token == 0 || parent->start_token > child_token)
            {
                return std::nullopt;
            }
            if (StopPolicy::is_shared_server_image(parent->image))
            {
                return parent_pid;
            }
            child_pid = parent_pid;
            child_token = parent->start_token;
            current = std::move(parent);
        }
        return std::nullopt;
    }

    namespace
    {
        // The ended-process ledger's storage (see ProcessSupervisor.hpp).
        struct EndedProcessLedger
        {
            std::mutex mutex;
            std::deque<EndedProcessRecord> records;
            std::uint64_t next_seq = 1;
        };

        [[nodiscard]] EndedProcessLedger& ended_process_ledger()
        {
            static EndedProcessLedger ledger;
            return ledger;
        }

        [[nodiscard]] std::string fold_path_text(std::string_view text)
        {
            std::string out(text);
            for (char& c : out)
            {
                if (c == '\\')
                {
                    c = '/';
                }
                else if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return out;
        }
    } // namespace

    std::uint64_t ended_process_ledger_mark()
    {
        auto& ledger = ended_process_ledger();
        std::lock_guard<std::mutex> lock(ledger.mutex);
        return ledger.next_seq;
    }

    std::vector<EndedProcessRecord> ended_processes_since(std::uint64_t mark)
    {
        auto& ledger = ended_process_ledger();
        std::lock_guard<std::mutex> lock(ledger.mutex);
        std::vector<EndedProcessRecord> out;
        for (const auto& record : ledger.records)
        {
            if (record.seq >= mark)
            {
                out.push_back(record);
            }
        }
        return out;
    }

    void note_ended_process(long long pid, std::string image, std::string command_line, std::string session)
    {
        auto& ledger = ended_process_ledger();
        std::lock_guard<std::mutex> lock(ledger.mutex);
        ledger.records.push_back(EndedProcessRecord{.seq = ledger.next_seq++,
            .pid = pid,
            .image = std::move(image),
            .command_line = std::move(command_line),
            .session = std::move(session)});
        while (ledger.records.size() > kEndedProcessLedgerCapacity)
        {
            ledger.records.pop_front();
        }
    }

    std::vector<EndedProcessRecord> ended_processes_of_worktree(
        const std::vector<EndedProcessRecord>& ended, const std::string& working_dir, const std::string& job_session)
    {
        std::vector<EndedProcessRecord> out;
        std::string needle = fold_path_text(working_dir);
        while (!needle.empty() && needle.back() == '/')
        {
            needle.pop_back();
        }
        if (needle.empty())
        {
            return out;
        }
        for (const auto& record : ended)
        {
            if (!job_session.empty() && record.session == job_session)
            {
                continue; // the job's own cancel/timeout sweep, not another session's drain
            }
            const std::string haystack = fold_path_text(record.command_line);
            // A path boundary after the worktree name: D:/w/session-1 must not match D:/w/session-10/...
            for (std::size_t at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + 1))
            {
                const std::size_t end = at + needle.size();
                if (end == haystack.size() || haystack[end] == '/' || haystack[end] == '"' || haystack[end] == ' ')
                {
                    out.push_back(record);
                    break;
                }
            }
        }
        return out;
    }

    namespace
    {
        // The production lookup for shared_server_ancestor:
        // ONE process-table snapshot (taken lazily, on the first question --
        // callers make one of these per pass, after they listed their
        // candidates, so every listed pid that existed then is in it) plus a
        // per-pid live start token. Windows' recorded ppid never changes, so
        // the snapshot stays right for every pid in it; POSIX's snapshot
        // carries the tokens itself.
        class SharedServerAncestry
        {
        public:
            [[nodiscard]] std::optional<long long> server_of(long long pid, unsigned long long start_token)
            {
                return shared_server_ancestor(pid, start_token, [this](long long p) { return entry_of(p); });
            }

        private:
            [[nodiscard]] std::optional<AncestryEntry> entry_of(long long pid)
            {
                if (!table_)
                {
                    table_.emplace();
                    for (auto& info : Platform::snapshot_processes(/*details=*/false))
                    {
                        const long long key = info.pid;
                        table_->emplace(key, std::move(info));
                    }
                }
                const auto it = table_->find(pid);
                if (it == table_->end())
                {
                    return std::nullopt;
                }
                AncestryEntry entry{.parent_pid = it->second.parent_pid, .start_token = it->second.start_token, .image = it->second.image};
                if (entry.start_token == 0)
                {
                    auto cached = tokens_.find(pid);
                    if (cached == tokens_.end())
                    {
                        cached = tokens_.emplace(pid, Platform::start_token(pid)).first;
                    }
                    entry.start_token = cached->second.value_or(0);
                }
                return entry;
            }

            std::optional<std::unordered_map<long long, Platform::ProcessInfo>> table_;
            std::unordered_map<long long, std::optional<unsigned long long>> tokens_;
        };
    } // namespace

    namespace
    {
        // The backend
        // selection both spawn arms make right after the test spawn hook and before any pipe exists. nullopt =
        // not a host launch (no AgentHostLaunchScope open on this thread -- only AgentSessionRegistry::start()/
        // restart() open one -- or the switch does not cover this launch kind): the stdio spawn below runs
        // exactly as before. Otherwise the AgentHostClient the AgentProcess delegates to, or the launch's named
        // error (spawn() then fails with it; nothing is left running).
        [[nodiscard]] std::optional<std::expected<std::shared_ptr<AgentHostClient>, Error>> try_spawn_via_agent_host(
            Platform::CommandSpec command, const std::string& session_id, bool supports_control_request_interrupt,
            std::shared_ptr<SessionHarness> control_harness)
        {
            const AgentHostLaunchScope* scope = AgentHostLaunchScope::current();
            if (scope == nullptr || session_id.empty())
            {
                return std::nullopt;
            }
            const AgentHostBackendResolution backend = resolve_agent_host_backend();
            if (!agent_host_backend_covers(backend.value, scope->kind()))
            {
                return std::nullopt;
            }
            AgentHostClient::LaunchRequest request;
            request.session_id = session_id;
            request.command = std::move(command);
            request.supports_control_request_interrupt = supports_control_request_interrupt;
            request.control_harness = std::move(control_harness); // The daemon keeps the control_request
            request.delimiter = HarnessRecipe{}.spool_delimiter; // every harness is newline-framed today
            request.kind = scope->kind();
            request.writer = scope->writer();
            auto launched = AgentHostClient::launch(request);
            if (!launched)
            {
                return std::optional<std::expected<std::shared_ptr<AgentHostClient>, Error>>(std::unexpected(launched.error()));
            }
            return std::optional<std::expected<std::shared_ptr<AgentHostClient>, Error>>(std::move(*launched));
        }

        // The host's PROCS_REPLY as the drain tick's TrackedProcess records (session_process rows): the child's
        // Job-tracker members as the HOST sees them. parent_pid / command_line are not on the wire (0 / empty).
        [[nodiscard]] std::vector<TrackedProcess> tracked_from_host_procs(const std::vector<AgentHost::ProcEntry>& procs)
        {
            std::vector<TrackedProcess> members;
            members.reserve(procs.size());
            for (const auto& entry : procs)
            {
                members.push_back(TrackedProcess{.pid = static_cast<long long>(entry.pid), .parent_pid = 0,
                    .start_time = entry.start_token, .image = entry.image, .command_line = {}});
            }
            return members;
        }
    } // namespace

#ifdef _WIN32
    // The argv entry: rendered ONCE into this OS's own form, then the one spawn
    // implementation below (so a test spawn hook sees the same SpawnRequest::command_line as before).
    // (moved this definition inside the Windows arm; the POSIX arm has its own, which hands
    // the argv to execve unrendered.)
    std::expected<std::unique_ptr<AgentProcess>, Error> AgentProcess::spawn(const Platform::CommandSpec& command,
        const std::string& session_id_for_log, bool supports_control_request_interrupt, std::shared_ptr<SessionHarness> control_harness)
    {
        return spawn(Platform::native_command_line(command), command.cwd, command.env_overrides, session_id_for_log,
            supports_control_request_interrupt, command.env_removals, command.separate_stderr, std::move(control_harness), command.priority,
            command.memory_limit);
    }

    namespace
    {
        // A spawned child's own reader thread used to set its `exited`
        // flag on EOF completely silently, which left nothing to diagnose a
        // relay gap from; this log makes it diagnosable. Same fopen/
        // fallback/timestamp shape as Server::write_lifecycle_log
        // (Mcp/Server.cpp), writing into the SAME .kaarne/server.log file
        // for one unified chronological trail — deliberately DUPLICATED
        // rather than shared, matching that file's own established
        // precedent for this exact small pattern (its own comment cites
        // main.cpp's write_crash_line as the sibling it also doesn't
        // share code with): Orchestrator has no dependency on Mcp, and
        // must not gain one just for a few lines of fopen/fprintf.
        void write_process_log(std::string_view line)
        {
            // This used to be unconditionally cwd-relative (no
            // env resolution at all) -- now shares the same root-candidate
            // chain (KAARNE_HOME/KAARNE_REPO_ROOT/KAARNE_PROJECT_ROOT/
            // CLAUDE_PROJECT_DIR, cwd only when none resolves) every other
            // ".kaarne/server.log" writer in this codebase uses.
            kaarne::append_server_log_line(line);
        }

        // kill()'s own descendant-tree walk. A
        // single TH32CS_SNAPPROCESS snapshot of every process on the
        // machine, reduced to just the (parent pid, pid) pairs, then a
        // plain BFS out from `root_pid` — this codebase's spawned child is
        // never more than a couple of shell hops deep, so there is no
        // need for anything fancier. Best-effort like kill() itself: a
        // failed snapshot (out of handles, permissions) returns an empty
        // list rather than an error, same as this file's other
        // diagnostic-not-load-bearing helpers.
        //
        // A CREATE_NO_WINDOW child gets a hidden console, so Windows spins
        // up a conhost.exe whose PARENT is the spawned cmd.exe, existing
        // before cmd executes its first instruction. Without an image
        // filter here, that conhost was included in the descendant list
        // and killed during cmd's ~0-5 ms console-init window, which
        // aborts cmd itself with STATUS_DLL_INIT_FAILED. Not killing
        // conhost/OpenConsole is always safe: it exits on its own once
        // its client console closes, so excluding it can never leak a
        // process — it only ever removes a kill that was never needed.
        // The list itself now lives in the portable
        // StopPolicy (same two names, same ASCII case-insensitive compare).
        [[nodiscard]] std::string narrow_utf8_best_effort(const std::wstring& wide); // defined below
        [[nodiscard]] bool is_console_host_image(const wchar_t* exe_file)
        {
            return StopPolicy::is_console_host_image(narrow_utf8_best_effort(exe_file), StopPolicy::Os::windows);
        }

        // Test seam -- see set_slow_descendant_enumeration_
        // for_test's own ProcessSupervisor.hpp comment. File-local, not
        // exposed outside this TU; the public setter below is the only way
        // to touch it.
        std::atomic<long long> g_slow_descendant_enumeration_ms_for_test{0};

        // Test seam -- see
        // set_inject_fake_leftover_pid_for_test's own ProcessSupervisor.hpp
        // comment. File-local, not exposed outside this TU.
        std::atomic<long long> g_inject_fake_leftover_pid_for_test{0};

        // The real creation time of `pid`, or nullopt when it
        // can't be read (exited, no access). Deliberately NOT
        // query_process_creation_time (below): that one carries the
        // KILL-TREE-PIDREUSE test seams, and the lineage walk must always
        // see the truth -- walk_descendants_by_lineage's own header comment.
        [[nodiscard]] std::optional<unsigned long long> real_process_creation_time(long long pid)
        {
            HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
            if (handle == nullptr)
            {
                return std::nullopt;
            }
            FILETIME creation{}, exit_time{}, kernel{}, user{};
            const BOOL ok = GetProcessTimes(handle, &creation, &exit_time, &kernel, &user);
            CloseHandle(handle);
            if (!ok)
            {
                return std::nullopt;
            }
            return (static_cast<unsigned long long>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
        }

        // `root_creation_time` is the root's own proven
        // creation time (kill_descendant_tree's original_root_identity) --
        // the anchor of the lineage rule in walk_descendants_by_lineage
        // (ProcessSupervisor.hpp), which replaced the ppid-only BFS that
        // looped forever on a stale-ppid cycle through the detached daemon.
        [[nodiscard]] std::vector<DWORD> collect_descendant_pids(DWORD root_pid, ULONGLONG root_creation_time)
        {
            if (const auto delay_ms = g_slow_descendant_enumeration_ms_for_test.load(); delay_ms > 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            }
            std::vector<DWORD> descendants;
            HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snapshot == INVALID_HANDLE_VALUE)
            {
                return descendants;
            }
            std::vector<ProcessTreeEntry> processes;
            PROCESSENTRY32W entry{};
            entry.dwSize = sizeof(entry);
            if (Process32FirstW(snapshot, &entry))
            {
                do
                {
                    // Console hosts are walked through (their own children,
                    // if any, keep the walk complete) but never returned --
                    // never added to the kill list.
                    processes.push_back({.pid = static_cast<long long>(entry.th32ProcessID),
                        .parent_pid = static_cast<long long>(entry.th32ParentProcessID),
                        .is_console_host = is_console_host_image(entry.szExeFile)});
                } while (Process32NextW(snapshot, &entry));
            }
            CloseHandle(snapshot);

            for (long long pid : walk_descendants_by_lineage(
                     processes, static_cast<long long>(root_pid), root_creation_time, real_process_creation_time))
            {
                descendants.push_back(static_cast<DWORD>(pid));
            }
            // Test seam -- see
            // set_inject_fake_leftover_pid_for_test's own ProcessSupervisor.hpp
            // comment: unconditionally appended (never actually alive, so no
            // real OpenProcess call above will ever remove it) so a test can
            // pin a guaranteed-undead descendant by construction instead of
            // racing a real process's own spawn timing against a deadline.
            if (const auto fake_pid = g_inject_fake_leftover_pid_for_test.load(); fake_pid != 0)
            {
                descendants.push_back(static_cast<DWORD>(fake_pid));
            }
            return descendants;
        }

        // ===== KILL-TREE-PIDREUSE =====
        //
        // FAILURE MODE: an unrelated browser tree could be
        // killed by kill_descendant_tree's own settle loop re-
        // enumerating descendants of the SAME NUMERIC root_pid for up to
        // 3-12s AFTER the root process had already exited -- the moment
        // that pid gets reused by ANY new process (a browser launched from
        // a short-lived terminal/launcher, whose own parent pid is
        // therefore dead and reusable), everything Windows' stale
        // ParentProcessId field reports as "under" it gets TerminateProcess
        // 'd, with no check that root_pid still names the SAME process, no
        // check that a victim was ever actually a descendant while root was
        // alive, and no image-path guard at all. The helpers below close
        // all three gaps; kill_descendant_tree's own body (this file,
        // below) is what wires them together.
        //
        // A process's (pid, creation-time) pair is the identity unit every
        // guard below keys off: two different processes can never share
        // both, even across pid reuse -- Windows never hands out the exact
        // same FILETIME to two different processes that could plausibly
        // share a pid, so a mismatch is unambiguous proof of reuse.
        [[nodiscard]] ULONGLONG filetime_to_u64(const FILETIME& ft)
        {
            return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        }

        // KILL-TREE-PIDREUSE test seam -- see this file's own
        // ProcessSupervisor.hpp header comment on
        // set_inject_fake_root_reuse_for_test. g_fake_reuse_pid_for_test
        // == 0 means disabled; query_process_creation_time below consults
        // this before ever touching the OS.
        std::atomic<long long> g_fake_reuse_pid_for_test{0};
        std::atomic<long long> g_fake_reuse_creation_time_for_test{0};
        std::atomic<int> g_fake_reuse_real_calls_remaining_for_test{0};

        // KILL-TREE-PIDREUSE-2 test seam -- see this file's
        // own ProcessSupervisor.hpp header comment on
        // set_inject_fake_victim_reuse_for_test. Deliberately separate
        // atomics from the root-reuse trio above (rather than reusing them):
        // a single test may need the root to stay genuinely Alive while ONLY
        // one specific victim pid appears reused, and vice versa -- the two
        // seams must be independently armable. query_process_identity below
        // consults this before returning.
        std::atomic<long long> g_fake_victim_reuse_pid_for_test{0};
        std::atomic<long long> g_fake_victim_reuse_creation_time_for_test{0};
        std::atomic<int> g_fake_victim_reuse_real_calls_remaining_for_test{0};

        // Resolves `pid`'s own creation time via a FRESH OpenProcess +
        // GetProcessTimes call -- nullopt when `pid` names no live process
        // right now (already exited, permissions, or never existed).
        // PROCESS_QUERY_LIMITED_INFORMATION is the least-privilege right
        // this needs, same discipline AgentSessionStore.cpp's own
        // stop_by_pid pid-reuse guard already established.
        [[nodiscard]] std::optional<ULONGLONG> query_process_creation_time(DWORD pid)
        {
            if (const auto fake_pid = g_fake_reuse_pid_for_test.load();
                fake_pid != 0 && static_cast<DWORD>(fake_pid) == pid)
            {
                if (g_fake_reuse_real_calls_remaining_for_test.fetch_sub(1) <= 0)
                {
                    g_fake_reuse_real_calls_remaining_for_test.store(0); // clamp -- avoid unbounded negative drift
                    return static_cast<ULONGLONG>(g_fake_reuse_creation_time_for_test.load());
                }
            }
            HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (handle == nullptr)
            {
                return std::nullopt;
            }
            FILETIME creation{}, exit_time{}, kernel{}, user{};
            const BOOL ok = GetProcessTimes(handle, &creation, &exit_time, &kernel, &user);
            CloseHandle(handle);
            if (!ok)
            {
                return std::nullopt;
            }
            return filetime_to_u64(creation);
        }

        // A candidate's full identity for the victim-identity re-check and
        // the image guard -- one OpenProcess call
        // serves both GetProcessTimes and QueryFullProcessImageNameW.
        // nullopt when `pid` names no live process right now; `image_path`
        // may still be empty even when `creation_time` resolved (the image
        // mapping can be gone a hair before the process object itself is --
        // same tolerance AgentSessionStore.cpp's own stop_by_pid already
        // has for this exact gap).
        struct ProcessIdentity
        {
            ULONGLONG creation_time = 0;
            std::wstring image_path;
        };

        [[nodiscard]] std::optional<ProcessIdentity> query_process_identity(DWORD pid)
        {
            HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (handle == nullptr)
            {
                return std::nullopt;
            }
            FILETIME creation{}, exit_time{}, kernel{}, user{};
            if (!GetProcessTimes(handle, &creation, &exit_time, &kernel, &user))
            {
                CloseHandle(handle);
                return std::nullopt;
            }
            ProcessIdentity identity;
            identity.creation_time = filetime_to_u64(creation);
            wchar_t buffer[32768];
            DWORD length = static_cast<DWORD>(std::size(buffer));
            if (QueryFullProcessImageNameW(handle, 0, buffer, &length))
            {
                identity.image_path.assign(buffer, length);
            }
            CloseHandle(handle);

            // KILL-TREE-PIDREUSE-2 test seam -- see
            // set_inject_fake_victim_reuse_for_test's own ProcessSupervisor.hpp
            // comment. Only overrides the creation_time just resolved for
            // real above, and only once real_calls_before_reuse calls for
            // this exact pid have already passed through unchanged -- the
            // image_path stays the genuine one this real OpenProcess call
            // just observed.
            if (const auto fake_pid = g_fake_victim_reuse_pid_for_test.load();
                fake_pid != 0 && static_cast<DWORD>(fake_pid) == pid)
            {
                if (g_fake_victim_reuse_real_calls_remaining_for_test.fetch_sub(1) <= 0)
                {
                    g_fake_victim_reuse_real_calls_remaining_for_test.store(0); // clamp -- avoid unbounded negative drift
                    identity.creation_time = static_cast<ULONGLONG>(g_fake_victim_reuse_creation_time_for_test.load());
                }
            }
            return identity;
        }

        // Best-effort UTF-8 narrowing purely for write_process_log lines
        // below -- never load-bearing, so a conversion failure just logs an
        // empty image rather than failing the guard it's reporting on.
        [[nodiscard]] std::string narrow_utf8_best_effort(const std::wstring& wide)
        {
            if (wide.empty())
            {
                return {};
            }
            const int narrow_len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (narrow_len <= 0)
            {
                return {};
            }
            std::string result(static_cast<std::size_t>(narrow_len - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, result.data(), narrow_len, nullptr, nullptr);
            return result;
        }

        [[nodiscard]] std::wstring image_basename(const std::wstring& image_path)
        {
            const auto slash = image_path.find_last_of(L"\\/");
            return slash == std::wstring::npos ? image_path : image_path.substr(slash + 1);
        }

        // Fix item 3's absolute floor: NEVER a process whose image is a
        // browser/shell/IDE, no matter what any other signal (including
        // "recorded as a live descendant while root was alive") says --
        // this is the exact category of process a user's browser tree
        // consists of, and it must never be reachable through any path in
        // this file again.
        //
        // KILL-HOST-GUARD: the console hosts and the user's desktop app join the
        // floor. On Windows 11 ONE WindowsTerminal.exe hosts every console
        // window of the user (OpenConsole.exe/conhost.exe are its per-console
        // servers); killing it takes the user's desktop app down with it.
        // conhost/OpenConsole were already skipped by the BFS
        // (is_console_host_image) -- listing them here also closes the
        // Reused-root fallback path and any future caller.
        //
        // The list moved, verbatim, into the
        // portable StopPolicy (StopPolicy.cpp kWindowsHardBlocked).
        [[nodiscard]] bool is_hard_blocked_image(const std::wstring& image_path)
        {
            return StopPolicy::is_hard_blocked_image(narrow_utf8_best_effort(image_path), StopPolicy::Os::windows);
        }

        // Fix item 3's allowlist -- Kaarne's own binaries, this codebase's
        // established stand-in images (cmd/ping/powershell, this file's
        // own is_console_host_image comment and every test in
        // process_supervisor_test.cpp), and the handful of real harness/
        // tool processes Kaarne legitimately spawns (claude, node, git).
        // Never sufficient on its own to DISCOVER a candidate (see
        // gather_candidates below -- this only ever narrows a list already
        // produced by a trust-respecting walk), only to avoid refusing a
        // legitimate, already-reachable stand-in that was recorded before
        // this exact per-pid identity/image plumbing existed.
        //
        // list moved verbatim into StopPolicy (kWindowsTrusted).
        [[nodiscard]] bool is_trusted_standin_image(const std::wstring& image_path)
        {
            return StopPolicy::is_trusted_standin_image(narrow_utf8_best_effort(image_path), StopPolicy::Os::windows);
        }

        // Defined with the Job Object tracker helpers below; declared here
        // so kill_candidates_with_guards applies the SAME shared-server
        // refusal.
        [[nodiscard]] bool is_shared_server_image(const std::wstring& image_path);

        // The live http daemon cannot be
        // protected by image like the floor above -- a session's own stdio
        // MCP kaarne.exe shares its image and is a legitimate tree member (it
        // is on the trusted list above). So the daemon is protected by IDENTITY
        // instead: (pid, creation time) from <kaarne_home_dir()>/
        // daemon-process.json, the record every bound http daemon writes
        // (DaemonControl.cpp -- compiled into the executables, not this
        // library, hence the two fields are read here directly). Tolerant:
        // missing/malformed file = no daemon to protect. The creation time
        // keeps a reused pid from being mistaken for the daemon, same unit
        // (FILETIME as one u64) as filetime_to_u64 above.
        struct DaemonIdentity
        {
            DWORD pid = 0;
            ULONGLONG creation_time = 0;
        };

        [[nodiscard]] std::optional<DaemonIdentity> read_daemon_identity()
        {
            std::ifstream in(kaarne_home_dir() / "daemon-process.json", std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            const auto json = nlohmann::json::parse(buffer.str(), nullptr, false);
            if (json.is_discarded() || !json.is_object())
            {
                return std::nullopt;
            }
            const auto pid = json.find("pid");
            const auto created = json.find("creationTime");
            if (pid == json.end() || !pid->is_number_unsigned() || created == json.end() || !created->is_number_unsigned())
            {
                return std::nullopt;
            }
            return DaemonIdentity{pid->get<DWORD>(), created->get<ULONGLONG>()};
        }

        // Fix item 1's root-identity unit -- root_pid's own (creation-time)
        // as resolved ONCE at kill_descendant_tree's own entry, either from
        // the caller's already-open, authoritative HANDLE (immune to pid
        // reuse by construction -- a HANDLE is a kernel object reference,
        // never looked up by pid) or, absent one, a fresh OpenProcess of
        // our own. `resolved` false means root's own identity could not be
        // established AT ALL (root already gone before this call even
        // started, or a permissions failure) -- classify_root_state below
        // treats that as maximally conservative (Reused-equivalent: never
        // trust a fresh walk).
        struct RootIdentity
        {
            bool resolved = false;
            ULONGLONG creation_time = 0;
        };

        [[nodiscard]] RootIdentity resolve_root_identity(HANDLE root_handle, DWORD root_pid)
        {
            RootIdentity identity;
            if (root_handle != nullptr)
            {
                FILETIME creation{}, exit_time{}, kernel{}, user{};
                if (GetProcessTimes(root_handle, &creation, &exit_time, &kernel, &user))
                {
                    identity.resolved = true;
                    identity.creation_time = filetime_to_u64(creation);
                }
                return identity;
            }
            if (const auto creation_time = query_process_creation_time(root_pid))
            {
                identity.resolved = true;
                identity.creation_time = *creation_time;
            }
            return identity;
        }

        // Fix item 1's own three-way root classification, re-evaluated at
        // the top of EVERY pass/poll below (never just once): the whole
        // point is to catch a reuse that happens mid-settle-window, not
        // just one that already happened before this function was called.
        //
        //   Alive          -- root_pid still names the exact same process
        //                      (same creation time, or the caller's own
        //                      live handle says so directly). An ordinary
        //                      BFS from it is exactly as trustworthy as it
        //                      always was.
        //   GoneNotReused   -- root_pid names NO live process right now.
        //                      Windows does not scrub a dead process's
        //                      ParentProcessId out of its exited children's
        //                      own records, so an ordinary BFS-by-PPID from
        //                      this exact numeric pid is STILL safe here --
        //                      nothing else has claimed the pid to be
        //                      confused with (this is exactly the
        //                      settle-window shape: root already
        //                      terminated, a late grandchild's PPID still
        //                      correctly points at it).
        //   Reused          -- root_pid now names a DIFFERENT live process
        //                      (a different creation time). This is the
        //                      pid-reuse failure itself: a fresh BFS from
        //                      here would walk the NEW process's tree, not
        //                      ours. Never trusted again for the rest of
        //                      this call.
        enum class RootState
        {
            Alive,
            GoneNotReused,
            Reused,
        };

        [[nodiscard]] RootState classify_root_state(HANDLE root_handle, DWORD root_pid, const RootIdentity& original)
        {
            if (!original.resolved)
            {
                return RootState::Reused;
            }
            if (root_handle != nullptr)
            {
                DWORD exit_code = 0;
                if (GetExitCodeProcess(root_handle, &exit_code) && exit_code == STILL_ACTIVE)
                {
                    return RootState::Alive;
                }
                // The handle's own object has exited (or its state
                // couldn't even be confirmed) -- fall through to the
                // pid-based reuse check below, same as the no-handle path,
                // since the handle alone can never say whether some OTHER
                // process has since claimed this numeric pid.
            }
            const auto fresh = query_process_creation_time(root_pid);
            if (!fresh.has_value())
            {
                return RootState::GoneNotReused;
            }
            return (*fresh == original.creation_time) ? RootState::Alive : RootState::Reused;
        }

        // Fix item 1's "snapshot of (pid, CreationTime) pairs taken
        // before/at kill" -- every pid this call has ever seen while root
        // was NOT in the Reused state (i.e. Alive or GoneNotReused, both
        // safe-to-walk), keyed by its own recorded identity at first
        // observation. This is what expand_trusted_descendants below falls
        // back to once (if) root transitions to Reused, and what
        // kill_candidates_with_guards' own victim-identity/image checks
        // consult for "was this ever legitimately part of the tree".
        struct TrustedDescendant
        {
            ULONGLONG creation_time = 0;
            std::wstring image_path;
        };

        // Only ever called once root_state == Reused (see gather_candidates
        // below): re-derives candidates WITHOUT trusting root_pid's own
        // numeric identity again -- still-alive trusted members, plus their
        // own later children whose creation time is newer than
        // `snapshot_cutoff_time` (the last moment root was confirmed safe
        // to walk) AND whose parent chain resolves RIGHT NOW to a trusted
        // member with a matching creation time (guards the parent slot
        // itself also having been reused). Never discovers anything by
        // image name alone -- is_trusted_standin_image is a narrowing
        // filter applied later (kill_candidates_with_guards), not a
        // discovery mechanism, so a reused root's own fresh, unrelated tree
        // can never be reached through here no matter what any of its
        // processes are named.
        [[nodiscard]] std::vector<DWORD> expand_trusted_descendants(
            std::unordered_map<DWORD, TrustedDescendant>& trusted_descendants, ULONGLONG snapshot_cutoff_time)
        {
            std::vector<DWORD> candidates;
            candidates.reserve(trusted_descendants.size());
            for (const auto& [pid, record] : trusted_descendants)
            {
                candidates.push_back(pid);
            }

            HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snapshot == INVALID_HANDLE_VALUE)
            {
                return candidates;
            }
            std::vector<std::pair<DWORD, DWORD>> parent_pairs; // (parent_pid, pid)
            PROCESSENTRY32W entry{};
            entry.dwSize = sizeof(entry);
            if (Process32FirstW(snapshot, &entry))
            {
                do
                {
                    if (!is_console_host_image(entry.szExeFile))
                    {
                        parent_pairs.emplace_back(entry.th32ParentProcessID, entry.th32ProcessID);
                    }
                } while (Process32NextW(snapshot, &entry));
            }
            CloseHandle(snapshot);

            // Fixed-point walk: a newly-trusted child can itself become the
            // parent of an even-later grandchild discovered within this
            // SAME call (the settle loop calls this repeatedly, so multi-
            // hop growth across separate calls still happens naturally
            // too) -- matches the ordinary trusted-BFS path's own multi-hop
            // reach (collect_descendant_pids does a full BFS in one shot).
            bool changed = true;
            while (changed)
            {
                changed = false;
                for (const auto& [parent_pid, pid] : parent_pairs)
                {
                    if (trusted_descendants.count(pid))
                    {
                        continue;
                    }
                    const auto parent_it = trusted_descendants.find(parent_pid);
                    if (parent_it == trusted_descendants.end())
                    {
                        continue;
                    }
                    const auto identity = query_process_identity(pid);
                    if (!identity)
                    {
                        continue;
                    }
                    const auto parent_creation_time_now = query_process_creation_time(parent_pid);
                    if (!parent_creation_time_now || *parent_creation_time_now != parent_it->second.creation_time)
                    {
                        continue; // the parent slot itself has ALSO been reused since it was recorded.
                    }
                    if (identity->creation_time <= snapshot_cutoff_time)
                    {
                        continue; // not created after the last confirmed-safe moment -- do not adopt it.
                    }
                    trusted_descendants.emplace(pid, TrustedDescendant{identity->creation_time, identity->image_path});
                    candidates.push_back(pid);
                    changed = true;
                }
            }
            return candidates;
        }

        // One pass/poll's own candidate list -- the single place
        // kill_descendant_tree's own loops below decide between an
        // ordinary trust-respecting BFS (root_state != Reused) and the
        // restricted trusted-snapshot fallback (root_state == Reused).
        // Every raw BFS hit gets recorded into `trusted_descendants` on
        // first sight (if its own identity still resolves), which is what
        // lets a LATER pass -- even after root transitions to Reused --
        // still have a legitimate snapshot to fall back to.
        [[nodiscard]] std::vector<DWORD> gather_candidates(RootState root_state, DWORD win_root_pid,
            ULONGLONG root_creation_time, std::unordered_map<DWORD, TrustedDescendant>& trusted_descendants,
            ULONGLONG& last_trusted_snapshot_time)
        {
            if (root_state != RootState::Reused)
            {
                const auto raw = collect_descendant_pids(win_root_pid, root_creation_time);
                for (DWORD pid : raw)
                {
                    if (trusted_descendants.count(pid))
                    {
                        continue;
                    }
                    if (const auto identity = query_process_identity(pid))
                    {
                        trusted_descendants.emplace(pid, TrustedDescendant{identity->creation_time, identity->image_path});
                    }
                }
                FILETIME now{};
                GetSystemTimeAsFileTime(&now);
                last_trusted_snapshot_time = filetime_to_u64(now);
                return raw;
            }
            return expand_trusted_descendants(trusted_descendants, last_trusted_snapshot_time);
        }

        // Fix items 2+3 -- called with whatever gather_candidates just
        // returned, right before each one's own TerminateProcess.
        [[nodiscard]] int kill_candidates_with_guards(
            const std::vector<DWORD>& candidates, const std::unordered_map<DWORD, TrustedDescendant>& trusted_descendants)
        {
            int killed = 0;
            // Never this process itself,
            // never the live http daemon -- resolved once per pass (only
            // reached with a non-empty candidate list).
            const DWORD self_pid = GetCurrentProcessId();
            const auto daemon = read_daemon_identity();
            SharedServerAncestry ancestry; // One table per pass, after the candidates were gathered
            for (DWORD pid : candidates)
            {
                // Victim identity: a FRESH query, never the
                // one gather_candidates recorded a moment ago -- this is
                // exactly what closes the TOCTOU window between
                // enumeration and this kill attempt, the same hazard the
                // root-identity anchor closes for the root itself.
                const auto identity = query_process_identity(pid);
                if (!identity)
                {
                    continue; // already gone -- same tolerance this function always had.
                }

                if (pid == self_pid || (daemon && daemon->pid == pid && daemon->creation_time == identity->creation_time))
                {
                    write_process_log("kill-tree refused pid=" + std::to_string(pid) + " image="
                        + narrow_utf8_best_effort(identity->image_path)
                        + (pid == self_pid ? " reason=protected-self" : " reason=protected-daemon"));
                    continue;
                }

                const auto trusted_it = trusted_descendants.find(pid);
                const bool was_trusted_while_root_alive = trusted_it != trusted_descendants.end();

                if (was_trusted_while_root_alive && trusted_it->second.creation_time != identity->creation_time)
                {
                    // This pid has ALSO been reused, between whenever it
                    // was first recorded and right now.
                    write_process_log(
                        "kill-tree refused pid=" + std::to_string(pid) + " reason=pid-reused-between-enumerate-and-kill");
                    continue;
                }

                const std::wstring& image_path = (was_trusted_while_root_alive && !trusted_it->second.image_path.empty())
                    ? trusted_it->second.image_path
                    : identity->image_path;

                if (is_hard_blocked_image(image_path))
                {
                    write_process_log(
                        "kill-tree refused pid=" + std::to_string(pid) + " image=" + narrow_utf8_best_effort(image_path)
                        + " reason=hard-blocked-image");
                    continue;
                }
                // The shared sccache/
                // mspdbsrv server is a GENUINE descendant of whichever build
                // job's compile first spawned it (sccache's client starts the
                // server detached, but the parent-pid lineage is real while
                // the client lives) -- so this walk trusted it, and a build
                // cancel/timeout/session stop terminated the machine-wide
                // server every other build compiles through. The Job Object
                // tracker's kill paths already refused these images
                // (is_never_kill_tracked); this walk never did.
                if (is_shared_server_image(image_path))
                {
                    write_process_log(
                        "kill-tree refused pid=" + std::to_string(pid) + " image=" + narrow_utf8_best_effort(image_path)
                        + " reason=shared-build-server");
                    continue;
                }
                // Nor the compilers it runs for every session's build.
                if (const auto server = ancestry.server_of(static_cast<long long>(pid), identity->creation_time))
                {
                    write_process_log("kill-tree refused pid=" + std::to_string(pid) + " image=" + narrow_utf8_best_effort(image_path)
                        + " reason=shared-server-descendant server=" + std::to_string(*server));
                    continue;
                }
                if (!was_trusted_while_root_alive && !is_trusted_standin_image(image_path))
                {
                    write_process_log(
                        "kill-tree refused pid=" + std::to_string(pid) + " image=" + narrow_utf8_best_effort(image_path)
                        + " reason=untrusted-image-never-observed-while-root-alive");
                    continue;
                }

                HANDLE descendant_handle = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
                if (descendant_handle != nullptr)
                {
                    TerminateProcess(descendant_handle, 1);
                    CloseHandle(descendant_handle);
                    ++killed;
                }
            }
            return killed;
        }
        // ===== end KILL-TREE-PIDREUSE helpers =====

        // read_output(max_bytes)'s capped path below cuts output_buffer at
        // a raw byte offset with no UTF-8 awareness. When that offset
        // lands mid-multi-byte-character, the two halves get flushed as
        // separate transcript chunks, each independently persisted and
        // SSE-framed (Mcp/ApiRoutes.cpp) -- the dashboard's client-side
        // TextDecoder decodes each SSE payload statelessly, so a
        // character split across chunks silently becomes replacement-
        // character garbage. Same boundary-walking idea as
        // ToolsOrchestrator.cpp's own truncate_utf8_safe (added for a
        // different, TEXT-DROPPING operation -- json::dump() preview
        // truncation), but deliberately NOT shared with it: Orchestrator
        // has no dependency on Mcp (see write_process_log's own comment
        // just above for the established precedent of duplicating a few
        // lines here rather than reaching across that boundary), and this
        // caller's contract is different anyway -- it never drops bytes,
        // only chooses where to stop THIS tick's flush so the remainder
        // (partial character included) stays buffered for the next call.
        //
        // Returns the largest offset <= max_bytes such that `s[offset]`
        // (if it exists) is not a UTF-8 continuation byte (top two bits
        // `10`) -- i.e. a safe place to split `s` into [0, offset) and
        // [offset, end) without slicing a multi-byte character in half.
        // Precondition (matches every call site below): max_bytes <
        // s.size(), so s[max_bytes] is always a valid index to inspect.
        [[nodiscard]] std::size_t utf8_safe_cut_point(std::string_view s, std::size_t max_bytes)
        {
            std::size_t cut = max_bytes;
            while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
            {
                --cut;
            }
            return cut;
        }

        // The bug this exists for (the
        // reason EVERY Kaarne-spawned session's own `kaarne` MCP server
        // failed to connect while interactively-launched sessions worked
        // fine): main.cpp picks its transport off KAARNE_HTTP_PORT — set
        // in kaarned's own environment when IT runs as the HTTP dashboard
        // server. CreateProcessW's inherit-parent-environment default
        // flowed that variable through the spawned `claude` untouched and
        // into claude's OWN kaarne.exe MCP child, which then booted as a
        // second HTTP server (port already taken) instead of speaking
        // stdio — the stray server-log files in session working
        // dirs recorded exactly this ("started transport=http
        // bind=...:8779"). The child agent's world must not inherit THIS
        // process's transport/serving config; everything else (PATH,
        // ANTHROPIC_*, claude's own auth env, KAARNE_PROJECT_ROOT — which
        // .mcp.json sets explicitly per-project anyway) passes through
        // unchanged. Returns a CREATE_UNICODE_ENVIRONMENT-shaped block
        // (name=value\0...\0\0), or empty on the (never-observed) failure
        // to read the environment at all — caller falls back to plain
        // inheritance then, which is exactly the old behavior.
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
            std::vector<wchar_t> buffer(static_cast<std::size_t>(wide_len)); // includes the null terminator MultiByteToWideChar counts
            MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, buffer.data(), wide_len);
            return std::wstring(buffer.data()); // stop at the embedded null terminator, same as any C string
        }

        // See spawn()'s own header comment on `env_overrides`. Starts from
        // the ordinary inherited-minus-serving-config block, then applies
        // each override: an existing entry of the same name (case-
        // insensitive) is replaced in place rather than duplicated, and a
        // name not already present is appended.
        //
        // The base
        // entries below now come from EnvironmentSnapshot's ONE process-wide
        // startup snapshot (a private copy, safe to scrub/mutate freely) —
        // never a second live GetEnvironmentStringsW call. That live call,
        // paired with GitDiscovery.cpp/Terminal.cpp/this function's own
        // former per-spawn SetEnvironmentVariableW calls with no
        // synchronization between any of them, was the actual mechanism
        // behind a stripped child environment: a concurrent
        // SetEnvironmentVariableW-forced reallocation could interleave with
        // this read and hand back a torn block. Scrub/override/build logic
        // below is otherwise byte-for-byte unchanged.
        // `env_removals` — see spawn()'s own header comment.
        // Applied AFTER `env_overrides` so a name listed in both ends up
        // genuinely absent, not present-with-the-override-value.
        [[nodiscard]] std::vector<wchar_t> environment_block_without_serving_config(
            const std::vector<std::pair<std::string, std::string>>& env_overrides,
            const std::vector<std::string>& env_removals = {})
        {
            std::vector<std::wstring> raw_entries = EnvironmentSnapshot::snapshot_entries();
            if (raw_entries.empty())
            {
                // Never observed in practice -- same fallback the earlier
                // code had for GetEnvironmentStringsW() itself returning
                // nullptr: caller falls back to plain CreateProcessW
                // inheritance (lpEnvironment == nullptr) rather than
                // spawning a child against an artificially near-empty block.
                return {};
            }

            std::vector<std::wstring> entries;
            entries.reserve(raw_entries.size());
            for (auto& entry : raw_entries)
            {
                // kScrubbedAgentEnvPrefixes; Windows env names are case-insensitive.
                const bool scrub = is_scrubbed_agent_env_entry_of(std::wstring_view(entry));
                if (!scrub)
                {
                    entries.push_back(std::move(entry));
                }
            }

            // An override or a removal on a brand name uses its KAARNE_ spelling (Brand.hpp, CHILD ENVIRONMENTS).
            const BrandChildEnv brand_env_plan = brand_child_env(env_overrides, env_removals);

            for (const auto& [name, value] : brand_env_plan.overrides)
            {
                const std::wstring wide_name = utf8_to_wide(name);
                const std::wstring prefix = wide_name + L'=';
                const auto existing = std::find_if(entries.begin(), entries.end(), [&](const std::wstring& entry) {
                    return entry.size() >= prefix.size() && _wcsnicmp(entry.c_str(), prefix.c_str(), prefix.size()) == 0;
                });
                std::wstring replacement = prefix + utf8_to_wide(value);
                if (existing != entries.end())
                {
                    *existing = std::move(replacement);
                }
                else
                {
                    entries.push_back(std::move(replacement));
                }
            }

            if (!brand_env_plan.removals.empty())
            {
                std::vector<std::wstring> wide_removals;
                wide_removals.reserve(brand_env_plan.removals.size());
                for (const auto& name : brand_env_plan.removals)
                {
                    wide_removals.push_back(utf8_to_wide(name));
                }
                entries.erase(
                    std::remove_if(
                        entries.begin(), entries.end(),
                        [&](const std::wstring& entry) {
                            return std::any_of(wide_removals.begin(), wide_removals.end(), [&](const std::wstring& removed_name) {
                                const std::wstring prefix = removed_name + L'=';
                                return entry.size() >= prefix.size() && _wcsnicmp(entry.c_str(), prefix.c_str(), prefix.size()) == 0;
                            });
                        }),
                    entries.end());
            }

            std::vector<wchar_t> block;
            for (const auto& entry : entries)
            {
                block.insert(block.end(), entry.begin(), entry.end());
                block.push_back(L'\0');
            }
            block.push_back(L'\0'); // the block's own double-null terminator
            return block;
        }

        // Reads one `name=value` entry's own value out of a
        // CREATE_UNICODE_ENVIRONMENT-shaped block (the same shape
        // environment_block_without_serving_config above builds), case-
        // insensitive name match (Windows env semantics). nullopt if no
        // entry with that name exists at all.
        [[nodiscard]] std::optional<std::wstring> find_env_block_entry_value(
            const std::vector<wchar_t>& block, const wchar_t* name)
        {
            const std::wstring prefix = std::wstring(name) + L'=';
            for (const wchar_t* entry = block.data(); entry < block.data() + block.size() && *entry != L'\0';)
            {
                const std::size_t entry_len = wcslen(entry);
                if (entry_len >= prefix.size() && _wcsnicmp(entry, prefix.c_str(), prefix.size()) == 0)
                {
                    return std::wstring(entry + prefix.size(), entry_len - prefix.size());
                }
                entry += entry_len + 1;
            }
            return std::nullopt;
        }

        // The instrumentation/guard metric ("entry-count is
        // robust; exact-tool-presence checks are not") — non-empty
        // ';'-separated segment count of a PATH= value.
        [[nodiscard]] int count_non_empty_path_entries(const std::wstring& path_value)
        {
            int count = 0;
            std::size_t start = 0;
            while (start <= path_value.size())
            {
                const std::size_t sep = path_value.find(L';', start);
                const std::size_t end = (sep == std::wstring::npos) ? path_value.size() : sep;
                if (end > start)
                {
                    ++count;
                }
                if (sep == std::wstring::npos)
                {
                    break;
                }
                start = sep + 1;
            }
            return count;
        }

        // The "lacks %SystemRoot%\System32" guard
        // check. Built from `system_root`'s OWN live value in the SAME
        // block being checked, rather than an assumed "C:\Windows" literal
        // — sidesteps the short/long-path-form and drive-letter brittleness
        // of exact-tool-presence checks, while still
        // being a real presence check, not just an entry count. A trailing
        // separator on either side of the comparison is ignored.
        [[nodiscard]] bool path_contains_system_root_system32(const std::wstring& path_value, const std::wstring& system_root)
        {
            if (system_root.empty())
            {
                return false;
            }
            std::wstring expected = system_root;
            while (!expected.empty() && (expected.back() == L'\\' || expected.back() == L'/'))
            {
                expected.pop_back();
            }
            expected += L"\\System32";

            std::size_t start = 0;
            while (start <= path_value.size())
            {
                const std::size_t sep = path_value.find(L';', start);
                const std::size_t end = (sep == std::wstring::npos) ? path_value.size() : sep;
                std::wstring segment = path_value.substr(start, end - start);
                while (!segment.empty() && (segment.back() == L'\\' || segment.back() == L'/'))
                {
                    segment.pop_back();
                }
                if (!segment.empty() && segment.size() == expected.size()
                    && _wcsnicmp(segment.c_str(), expected.c_str(), segment.size()) == 0)
                {
                    return true;
                }
                if (sep == std::wstring::npos)
                {
                    break;
                }
                start = sep + 1;
            }
            return false;
        }

        // env override name, deliberately read via
        // getenv_string (not a _for_test seam) so a test can inject a
        // stripped PATH through the SAME override seam `env_overrides`
        // already provides (spawn()'s own header comment) rather than ever
        // mutating this test process's own real environment. "off"
        // (case-insensitive) disables the guard entirely; anything else
        // (including unset) leaves it active.
        // KAARNE_<name> set to "off", ASCII case-insensitively.
        [[nodiscard]] bool brand_env_is_off(std::string_view name_without_prefix)
        {
            const auto override_value = brand_env(name_without_prefix);
            if (!override_value || override_value->size() != 3)
            {
                return false;
            }
            const auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
            return lower((*override_value)[0]) == 'o' && lower((*override_value)[1]) == 'f' && lower((*override_value)[2]) == 'f';
        }

        [[nodiscard]] bool spawn_env_guard_disabled() { return brand_env_is_off("SPAWN_ENV_GUARD"); }

        // The lpDesktop of an agent-session spawn: the private agents desktop
        // (agent_desktop_for_spawn()'s header comment), nullptr = inherit this process's. KAARNE_AGENT_DESKTOP=off is
        // read on every call, so the user can turn it off for the next launch without a restart. The first
        // resolution and the first "off" are each logged once.
        [[nodiscard]] const wchar_t* agent_desktop_for_launch()
        {
            if (brand_env_is_off("AGENT_DESKTOP"))
            {
                static std::atomic<bool> logged_off{false};
                if (!logged_off.exchange(true))
                {
                    write_process_log("agent-desktop off (KAARNE_AGENT_DESKTOP=off): agent sessions start on this process's own desktop");
                }
                return nullptr;
            }
            const Platform::Win32::AgentDesktop desktop = Platform::Win32::agent_desktop();
            if (desktop.first)
            {
                write_process_log(desktop.desktop != nullptr
                        ? "agent-desktop created " + desktop.description
                        : "agent-desktop " + desktop.description + " -- agent sessions start on this process's own desktop");
            }
            return desktop.desktop;
        }

        // The directory the helper is looked for in (this binary's own); empty when that cannot be resolved.
        [[nodiscard]] std::filesystem::path interrupt_helper_dir()
        {
            const std::filesystem::path self = Platform::self_exe();
            return self.empty() || !self.has_parent_path() ? std::filesystem::path() : self.parent_path();
        }

        // Resolves the path to kaarne-interrupt-helper.exe
        // as a SIBLING of kaarned's own running executable — never PATH,
        // never the working directory (same "don't trust ambient
        // resolution" discipline as spawn()'s own
        // NoDefaultCurrentDirectoryInExePath fix) — the two binaries are
        // always built/installed side by side. Empty on any failure to
        // resolve kaarned's own path at all (never observed in practice).
        //
        // The helper has one file name; when it is not there the path is still that
        // file, so the caller's "failed or was not found" names the file that is missing.
        [[nodiscard]] std::wstring interrupt_helper_path()
        {
            const std::filesystem::path dir = interrupt_helper_dir();
            if (dir.empty())
            {
                return {};
            }
            return (dir / (std::string(Brand::kInterruptHelperBinaryName) + ".exe")).wstring();
        }

        // Spawns the interrupt helper for `target_pid` and waits for it to
        // exit — the whole console-attach dance it performs is
        // microseconds, so waiting (unlike Terminal.cpp's own
        // try_spawn_detached, which never waits since a terminal window
        // is meant to outlive the caller entirely) is what lets
        // AgentProcess::interrupt() report real success/failure back to
        // its own caller instead of a blind "the spawn succeeded".
        [[nodiscard]] bool run_interrupt_helper(DWORD target_pid)
        {
            const std::wstring helper_path = interrupt_helper_path();
            if (helper_path.empty())
            {
                return false;
            }
            std::wstring command_line = L"\"" + helper_path + L"\" " + std::to_wstring(target_pid);

            STARTUPINFOW startup_info{};
            startup_info.cb = sizeof(startup_info);
            PROCESS_INFORMATION process_info{};
            const BOOL started = CreateProcessW(
                nullptr, command_line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup_info, &process_info);
            if (!started)
            {
                return false;
            }
            // The dance is microseconds; 5s is a generous ceiling against
            // a truly wedged helper, not a real expected budget.
            WaitForSingleObject(process_info.hProcess, 5000);
            DWORD exit_code = 1;
            GetExitCodeProcess(process_info.hProcess, &exit_code);
            CloseHandle(process_info.hProcess);
            CloseHandle(process_info.hThread);
            return exit_code == 0;
        }

        // How long AgentProcess::interrupt() waits for the
        // child's OWN control_response before giving up and falling back to
        // the console helper. Deliberately NOT bounded on the live-verified
        // ~12s full round trip (control_response arriving -> the NEXT
        // message's own complete answer) — that number times a completely
        // different wait (a real model turn, involving an HTTP call and
        // inference) that this method never performs; write_input-and-return
        // is this class's normal follow-up shape everywhere else, and
        // interrupt() is no different once the ack itself is in. The
        // control_response ITSELF is the harness delivering a signal to its
        // own already-running event loop — no network call, no inference —
        // and was observed arriving near-instantly in the Planner's own live
        // experiment. 3000ms is generous headroom over that
        // (an order of magnitude), while still short enough that a
        // genuinely unsupported or hung harness falls back to the console
        // helper well within this route's own response-time expectations,
        // rather than a caller waiting the helper's full budget ON TOP of a
        // long stall here first.
        constexpr int kControlResponseWaitMs = 3000;

        // The request-id generator and the
        // substring-based control_response scan that lived here moved into
        // the session adapter (SessionHarness.cpp / ClaudeHarness.cpp's
        // parse_claude_control_response), which correlates structured
        // replies against its OWN outstanding ids.

        // ===== Job Object tracker helpers =====

        // Command lines can be enormous (a multi-KB launch prompt passed as
        // an argv entry); the tracker only needs enough to tell processes
        // apart by eye.
        constexpr std::size_t kMaxTrackedCommandLineChars = 2048;

        // Shared servers a SESSION can legitimately be the one that started
        // (a build inside a session spawns sccache's server / MSVC's
        // mspdbsrv detached the first time it's needed — so it lands in that
        // session's job) but that OTHER sessions and the daemon's own builds
        // depend on afterwards. Proven membership is not enough to kill
        // these: killing one mid-build breaks unrelated work. A REFUSAL list
        // only — nothing here ever selects a process to kill.
        //
        // list moved verbatim into StopPolicy (kWindowsShared).
        [[nodiscard]] bool is_shared_server_image(const std::wstring& image_path)
        {
            return StopPolicy::is_shared_server_image(narrow_utf8_best_effort(image_path), StopPolicy::Os::windows);
        }

        // The live http daemon, by identity
        // on the SAME handle that would be terminated -- a `--detach`ed daemon
        // launched from inside a session whose job breakaway failed is a
        // proven job member, and must still never be killed by that
        // session's stop/reap. See read_daemon_identity.
        [[nodiscard]] bool is_live_daemon_process(DWORD pid, HANDLE handle)
        {
            const auto daemon = read_daemon_identity();
            if (!daemon || daemon->pid != pid)
            {
                return false;
            }
            FILETIME creation{}, exit_time{}, kernel{}, user{};
            return GetProcessTimes(handle, &creation, &exit_time, &kernel, &user) && filetime_to_u64(creation) == daemon->creation_time;
        }

        [[nodiscard]] bool is_never_kill_tracked(DWORD pid, HANDLE handle, const std::wstring& image_path)
        {
            return pid == GetCurrentProcessId() || is_hard_blocked_image(image_path) || is_shared_server_image(image_path)
                || is_live_daemon_process(pid, handle);
        }

        [[nodiscard]] std::wstring query_image_path(HANDLE handle)
        {
            wchar_t buffer[32768];
            DWORD length = static_cast<DWORD>(std::size(buffer));
            if (QueryFullProcessImageNameW(handle, 0, buffer, &length))
            {
                return std::wstring(buffer, length);
            }
            return {};
        }

        // Best-effort command line via NtQueryInformationProcess(
        // ProcessCommandLineInformation = 60, Windows 8.1+), which needs
        // only PROCESS_QUERY_LIMITED_INFORMATION — no PEB reads, no
        // PROCESS_VM_READ. Resolved dynamically from ntdll so nothing links
        // against an undocumented export; any failure is just "".
        [[nodiscard]] std::string query_command_line(HANDLE handle)
        {
            using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
            static const auto nt_query = []() -> NtQueryInformationProcessFn {
                HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
                if (ntdll == nullptr)
                {
                    return nullptr;
                }
                return reinterpret_cast<NtQueryInformationProcessFn>(
                    reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationProcess")));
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
            if (wide.size() > kMaxTrackedCommandLineChars)
            {
                wide.resize(kMaxTrackedCommandLineChars);
            }
            return narrow_utf8_best_effort(wide);
        }

        // pid -> (parent pid, exe basename) for every process right now; one
        // Toolhelp snapshot, empty on failure.
        struct ToolhelpEntry
        {
            DWORD parent_pid = 0;
            std::wstring exe;
        };

        [[nodiscard]] std::unordered_map<DWORD, ToolhelpEntry> snapshot_process_table()
        {
            std::unordered_map<DWORD, ToolhelpEntry> table;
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
                    table[entry.th32ProcessID] = ToolhelpEntry{entry.th32ParentProcessID, entry.szExeFile};
                } while (Process32NextW(snapshot, &entry));
            }
            CloseHandle(snapshot);
            return table;
        }

        // Fills start_time/image/command_line from an already-open handle
        // (PROCESS_QUERY_LIMITED_INFORMATION at least). False when the
        // process's times can't be read (identity unknown -> unusable).
        [[nodiscard]] bool fill_identity_from_handle(HANDLE handle, TrackedProcess& out, bool want_command_line)
        {
            FILETIME creation{}, exit_time{}, kernel{}, user{};
            if (!GetProcessTimes(handle, &creation, &exit_time, &kernel, &user))
            {
                return false;
            }
            out.start_time = filetime_to_u64(creation);
            if (const auto image = query_image_path(handle); !image.empty())
            {
                out.image = narrow_utf8_best_effort(image);
            }
            if (want_command_line)
            {
                out.command_line = query_command_line(handle);
            }
            return true;
        }

        [[nodiscard]] bool handle_still_active(HANDLE handle)
        {
            DWORD exit_code = 0;
            return GetExitCodeProcess(handle, &exit_code) && exit_code == STILL_ACTIVE;
        }

        // Every pid currently active in `job` (JobObjectBasicProcessIdList
        // lists live members only). Grows the buffer until the whole list
        // fits; empty on failure.
        [[nodiscard]] std::vector<DWORD> query_job_pids(HANDLE job)
        {
            std::vector<DWORD> pids;
            if (job == nullptr)
            {
                return pids;
            }
            std::size_t capacity = 64;
            for (int attempt = 0; attempt < 8; ++attempt)
            {
                const std::size_t bytes = sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + capacity * sizeof(ULONG_PTR);
                std::vector<unsigned char> buffer(bytes);
                auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buffer.data());
                const BOOL ok =
                    QueryInformationJobObject(job, JobObjectBasicProcessIdList, list, static_cast<DWORD>(bytes), nullptr);
                if (!ok && GetLastError() != ERROR_MORE_DATA)
                {
                    return pids;
                }
                if (ok && list->NumberOfProcessIdsInList >= list->NumberOfAssignedProcesses)
                {
                    pids.reserve(list->NumberOfProcessIdsInList);
                    for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i)
                    {
                        pids.push_back(static_cast<DWORD>(list->ProcessIdList[i]));
                    }
                    return pids;
                }
                capacity = std::max<std::size_t>(capacity * 2, static_cast<std::size_t>(list->NumberOfAssignedProcesses) + 16);
            }
            return pids;
        }
        // UTF-8 image path (TrackedProcess::image) -> wide basename, for the
        // wide-string image checks above.
        [[nodiscard]] std::wstring utf8_basename_wide(const std::string& image)
        {
            if (image.empty())
            {
                return {};
            }
            const int wide_len = MultiByteToWideChar(CP_UTF8, 0, image.c_str(), -1, nullptr, 0);
            if (wide_len <= 0)
            {
                return {};
            }
            std::wstring wide(static_cast<std::size_t>(wide_len - 1), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, image.c_str(), -1, wide.data(), wide_len);
            return image_basename(wide);
        }
        // ===== end Job Object tracker helpers =====
    } // namespace

    std::string agent_desktop_for_spawn()
    {
        return agent_desktop_for_launch() != nullptr ? Platform::Win32::agent_desktop().description : std::string();
    }

    std::optional<TrackedProcess> query_tracked_process(long long pid)
    {
        if (pid <= 0)
        {
            return std::nullopt;
        }
        HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (handle == nullptr)
        {
            return std::nullopt;
        }
        TrackedProcess record;
        record.pid = pid;
        const bool ok = handle_still_active(handle) && fill_identity_from_handle(handle, record, /*want_command_line=*/true);
        CloseHandle(handle);
        if (!ok)
        {
            return std::nullopt;
        }
        const auto table = snapshot_process_table();
        if (auto it = table.find(static_cast<DWORD>(pid)); it != table.end())
        {
            record.parent_pid = static_cast<long long>(it->second.parent_pid);
        }
        return record;
    }

    bool is_tracked_process_alive(const TrackedProcess& record)
    {
        if (record.pid <= 0 || record.start_time == 0)
        {
            return false;
        }
        HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(record.pid));
        if (handle == nullptr)
        {
            return false;
        }
        FILETIME creation{}, exit_time{}, kernel{}, user{};
        const bool alive = handle_still_active(handle) && GetProcessTimes(handle, &creation, &exit_time, &kernel, &user)
            && filetime_to_u64(creation) == record.start_time;
        CloseHandle(handle);
        return alive;
    }

    TerminateTrackedResult terminate_recorded_processes(const std::vector<TrackedProcess>& records)
    {
        TerminateTrackedResult result;
        SharedServerAncestry ancestry; // One table for the whole list, taken on first use
        for (const auto& record : records)
        {
            if (record.pid <= 0 || record.start_time == 0)
            {
                ++result.mismatch; // no identity to prove against -- never a kill candidate.
                continue;
            }
            const auto pid = static_cast<DWORD>(record.pid);
            HANDLE handle = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (handle == nullptr)
            {
                // Distinguish "gone" from "alive but we lack PROCESS_TERMINATE"
                // honestly, with a query-only open -- still never a kill.
                HANDLE query = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                if (query == nullptr)
                {
                    ++result.gone;
                    continue;
                }
                FILETIME creation{}, exit_time{}, kernel{}, user{};
                const bool same = handle_still_active(query) && GetProcessTimes(query, &creation, &exit_time, &kernel, &user)
                    && filetime_to_u64(creation) == record.start_time;
                CloseHandle(query);
                if (same)
                {
                    ++result.refused;
                    write_process_log("tracked-kill refused pid=" + std::to_string(pid) + " reason=access-denied");
                }
                else
                {
                    ++result.gone;
                }
                continue;
            }
            FILETIME creation{}, exit_time{}, kernel{}, user{};
            if (!handle_still_active(handle) || !GetProcessTimes(handle, &creation, &exit_time, &kernel, &user))
            {
                CloseHandle(handle);
                ++result.gone;
                continue;
            }
            if (filetime_to_u64(creation) != record.start_time)
            {
                // THE pid-reuse guard: same number, different process.
                CloseHandle(handle);
                ++result.mismatch;
                write_process_log(
                    "tracked-kill refused pid=" + std::to_string(pid) + " reason=start-time-mismatch (pid reused)");
                continue;
            }
            const std::wstring image = query_image_path(handle);
            // Also a recorded job member the shared build server runs (a cl.exe of any
            // session's build) -- see terminate_job_members.
            const bool never_kill = is_never_kill_tracked(pid, handle, image);
            const auto server = never_kill ? std::optional<long long>() : ancestry.server_of(record.pid, record.start_time);
            if (never_kill || server)
            {
                CloseHandle(handle);
                ++result.refused;
                write_process_log(
                    "tracked-kill refused pid=" + std::to_string(pid) + " image=" + narrow_utf8_best_effort(image)
                    + (server ? " reason=shared-server-descendant server=" + std::to_string(*server) : std::string(" reason=never-kill-image")));
                continue;
            }
            std::string command_line = record.command_line.empty() ? query_command_line(handle) : record.command_line; // DO 2, before the kill
            if (TerminateProcess(handle, 1))
            {
                ++result.killed;
                result.killed_pids.push_back(record.pid);
                write_process_log(
                    "tracked-kill recorded pid=" + std::to_string(pid) + " image=" + narrow_utf8_best_effort(image));
                note_ended_process(record.pid, narrow_utf8_best_effort(image), std::move(command_line), {});
            }
            else
            {
                ++result.refused;
            }
            CloseHandle(handle);
        }
        return result;
    }

    std::vector<TrackedProcess> enumerate_machine_processes()
    {
        std::vector<TrackedProcess> out;
        const auto table = snapshot_process_table();
        out.reserve(table.size());
        for (const auto& [pid, entry] : table)
        {
            if (pid == 0)
            {
                continue;
            }
            TrackedProcess record;
            record.pid = static_cast<long long>(pid);
            record.parent_pid = static_cast<long long>(entry.parent_pid);
            record.image = narrow_utf8_best_effort(entry.exe);
            if (HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid); handle != nullptr)
            {
                TrackedProcess detailed = record;
                if (fill_identity_from_handle(handle, detailed, /*want_command_line=*/true))
                {
                    record = std::move(detailed);
                }
                CloseHandle(handle);
            }
            out.push_back(std::move(record));
        }
        std::sort(out.begin(), out.end(), [](const TrackedProcess& a, const TrackedProcess& b) { return a.pid < b.pid; });
        return out;
    }

    std::string format_process_start_time(unsigned long long start_time)
    {
        if (start_time == 0)
        {
            return {};
        }
        FILETIME ft{};
        ft.dwLowDateTime = static_cast<DWORD>(start_time & 0xFFFFFFFFull);
        ft.dwHighDateTime = static_cast<DWORD>(start_time >> 32);
        SYSTEMTIME st{};
        if (!FileTimeToSystemTime(&ft, &st))
        {
            return {};
        }
        char buffer[32];
        std::snprintf(
            buffer, sizeof(buffer), "%04u-%02u-%02uT%02u:%02u:%02uZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
            st.wSecond);
        return buffer;
    }

    // See this function's own header
    // comment (ProcessSupervisor.hpp) for the full "why a free function"
    // rationale. Body moved here byte-for-byte from AgentProcess::kill()'s
    // own former inline loop — same re-snapshot-until-clean
    // TOCTOU-safe shape, same kMaxDescendantPasses bound, same best-effort
    // tolerance for a failed OpenProcess.
    void set_slow_descendant_enumeration_for_test(std::chrono::milliseconds delay)
    {
        g_slow_descendant_enumeration_ms_for_test.store(delay.count());
    }

    // See this function's own
    // ProcessSupervisor.hpp header comment.
    void set_inject_fake_leftover_pid_for_test(long long pid)
    {
        g_inject_fake_leftover_pid_for_test.store(pid);
    }

    // See
    // this function's own ProcessSupervisor.hpp header comment.
    void set_inject_fake_root_reuse_for_test(long long pid, unsigned long long fake_creation_time, int real_calls_before_reuse)
    {
        g_fake_reuse_creation_time_for_test.store(static_cast<long long>(fake_creation_time));
        g_fake_reuse_real_calls_remaining_for_test.store(real_calls_before_reuse);
        g_fake_reuse_pid_for_test.store(pid); // set last -- only "arms" the seam once the other two are already in place.
    }

    // See this function's own
    // ProcessSupervisor.hpp header comment.
    void set_inject_fake_victim_reuse_for_test(long long pid, unsigned long long fake_creation_time, int real_calls_before_reuse)
    {
        g_fake_victim_reuse_creation_time_for_test.store(static_cast<long long>(fake_creation_time));
        g_fake_victim_reuse_real_calls_remaining_for_test.store(real_calls_before_reuse);
        g_fake_victim_reuse_pid_for_test.store(pid); // set last -- only "arms" the seam once the other two are already in place.
    }

    bool is_hard_blocked_kill_image(const std::wstring& image_path)
    {
        return is_hard_blocked_image(image_path);
    }

    KillDescendantTreeResult kill_descendant_tree(
        long long root_pid, std::chrono::milliseconds settle_budget, std::chrono::milliseconds deadline,
        bool skip_settle_if_confirmed_clean_immediately, void* root_process_handle)
    {
        KillDescendantTreeResult result;
        const auto win_root_pid = static_cast<DWORD>(root_pid);
        HANDLE root_handle = static_cast<HANDLE>(root_process_handle);

        // root's own (pid, creation-time)
        // identity, resolved ONCE here -- everything below re-verifies
        // against THIS, never re-derives a fresh "original" mid-call. See
        // resolve_root_identity/classify_root_state's own comments (this
        // file, above) for the full three-way Alive/GoneNotReused/Reused
        // reasoning.
        const RootIdentity original_root_identity = resolve_root_identity(root_handle, win_root_pid);

        // Fix item 1's own "snapshot ... taken before/at kill" -- grows as
        // this call observes real descendants while root is safe to walk
        // (Alive or GoneNotReused); consulted by gather_candidates the
        // moment (if) root_state ever becomes Reused. Local to this call,
        // same lifetime as `result` -- deliberately NOT persisted across
        // separate kill_descendant_tree calls (each of Storage::
        // stop_by_pid's two calls, for instance, gets its own): a call
        // that finds root already Reused at its very own entry has nothing
        // safe to have recorded yet either way, and correctly yields empty
        // candidates rather than guessing.
        std::unordered_map<DWORD, TrustedDescendant> trusted_descendants;
        ULONGLONG last_trusted_snapshot_time = 0;

        // ONE overall wall-clock ceiling
        // across both loops below -- see this function's own
        // ProcessSupervisor.hpp header comment on `deadline`.
        const auto overall_deadline = std::chrono::steady_clock::now() + deadline;
        bool deadline_exceeded = false;
        // Fix-up #2 production gap: the ORIGINAL
        // version of this function only ever reported leftovers when
        // `deadline_exceeded` was true -- but the deadline is checked ONLY
        // at the top of each pass/poll, never after the LAST one. If the
        // pass loop below exhausts kMaxDescendantPasses without a single
        // snapshot coming back empty (a genuinely stubborn or still-
        // respawning tree, well inside the overall deadline on a fast
        // machine), or the settle loop's own settle_deadline (bounded by
        // settle_budget, a DIFFERENT and usually much smaller window than
        // overall_deadline) is reached without `kRequiredConsecutiveEmptyPolls`
        // ever being hit, this function used to fall through and return an
        // EMPTY leftover_pids anyway -- silently claiming a clean tree when
        // nothing had actually confirmed one, exactly the failure mode the
        // deadline mechanism exists to prevent. `confirmed_clean` is set
        // true only at the one place either loop already treats as "done"
        // -- a fresh snapshot that came back empty -- so the final report
        // below now fires whenever the tree was NOT confirmed clean, not
        // only when the deadline specifically was what stopped this call.
        bool confirmed_clean = false;
        // Whether the pass loop below EVER
        // actually saw a live descendant. False for the common childless-
        // stand-in case (the pass loop's very first snapshot already comes
        // back empty and breaks immediately, pass==0, nothing killed). Only
        // consulted below when the caller opted into
        // skip_settle_if_confirmed_clean_immediately (see this function's
        // own ProcessSupervisor.hpp header comment for why that's an opt-in,
        // not this function's default behavior).
        bool any_descendant_observed = false;

        constexpr int kMaxDescendantPasses = 3;
        for (int pass = 0; pass < kMaxDescendantPasses; ++pass)
        {
            if (std::chrono::steady_clock::now() >= overall_deadline)
            {
                deadline_exceeded = true;
                break;
            }
            ++result.passes;
            const RootState root_state = classify_root_state(root_handle, win_root_pid, original_root_identity);
            const auto candidate_pids = gather_candidates(root_state, win_root_pid, original_root_identity.creation_time,
                trusted_descendants, last_trusted_snapshot_time);
            if (candidate_pids.empty())
            {
                confirmed_clean = true;
                break; // a fresh snapshot just now found nothing left alive -- done.
            }
            any_descendant_observed = true;
            result.killed += kill_candidates_with_guards(candidate_pids, trusted_descendants);
        }

        // See this function's own header comment
        // (ProcessSupervisor.hpp) on settle_budget: a DIFFERENT window
        // than the passes above, for a descendant root_pid hasn't spawned
        // AT ALL yet. Polls at a fixed interval, killing anything found on
        // every pass, and stops EARLY once a few consecutive passes come
        // back empty (kRequiredConsecutiveEmptyPolls) rather than always
        // paying the full budget — but a pass that finds something resets
        // that counter, so a descendant that keeps showing up late (or
        // respawning) keeps this looping, right up to the budget (now also
        // capped by overall_deadline, never past it).
        //
        // ALSO gated on any_descendant_observed, but
        // ONLY when the caller passed skip_settle_if_confirmed_clean_
        // immediately=true (AgentProcess::kill()'s own call site, below --
        // see that call site's own comment). Every other caller (default
        // false) keeps this loop's exact earlier behavior: it still runs
        // whenever settle_budget is nonzero, REGARDLESS of whether the pass
        // loop above ever saw a descendant -- e.g. process_supervisor_
        // test.cpp:244's own "hadn't spawned yet at snapshot time" case,
        // and Storage::stop_by_pid's last-resort path, both deliberately
        // depend on this loop catching a descendant that does not exist AT
        // ALL when the pass loop above runs, not just one that's already
        // present and might respawn.
        //
        // This is the exact window in
        // which a reused pid is a risk (Storage::stop_by_pid's own 3000ms settle
        // call runs AFTER the recorded pid's own TerminateProcess, the
        // tests' 12000ms settle windows run well past their own root's
        // natural lifetime) -- root_state is re-classified on EVERY poll
        // below, not just once at entry, so a reuse landing mid-settle is
        // caught the very next iteration, not just at the top of this
        // function.
        const bool settle_gate = !skip_settle_if_confirmed_clean_immediately || any_descendant_observed;
        if (!deadline_exceeded && settle_budget.count() > 0 && settle_gate)
        {
            constexpr auto kSettlePollInterval = std::chrono::milliseconds(100);
            constexpr int kRequiredConsecutiveEmptyPolls = 3;
            const auto settle_deadline = (std::min)(std::chrono::steady_clock::now() + settle_budget, overall_deadline);
            int consecutive_empty_polls = 0;
            while (std::chrono::steady_clock::now() < settle_deadline && consecutive_empty_polls < kRequiredConsecutiveEmptyPolls)
            {
                std::this_thread::sleep_for(kSettlePollInterval);
                if (std::chrono::steady_clock::now() >= overall_deadline)
                {
                    deadline_exceeded = true;
                    break;
                }
                ++result.passes;
                const RootState root_state = classify_root_state(root_handle, win_root_pid, original_root_identity);
                const auto candidate_pids =
                    gather_candidates(root_state, win_root_pid, original_root_identity.creation_time, trusted_descendants,
                        last_trusted_snapshot_time);
                if (candidate_pids.empty())
                {
                    ++consecutive_empty_polls;
                    continue;
                }
                consecutive_empty_polls = 0;
                result.killed += kill_candidates_with_guards(candidate_pids, trusted_descendants);
            }
            if (consecutive_empty_polls >= kRequiredConsecutiveEmptyPolls)
            {
                confirmed_clean = true;
            }
        }

        if (!confirmed_clean)
        {
            const RootState final_root_state = classify_root_state(root_handle, win_root_pid, original_root_identity);
            for (DWORD pid : gather_candidates(final_root_state, win_root_pid, original_root_identity.creation_time,
                     trusted_descendants, last_trusted_snapshot_time))
            {
                result.leftover_pids.push_back(static_cast<long long>(pid));
            }
            // Fix-up #2: kept the exact "kill-tree deadline ..." text (any
            // existing log-scraping keys off it) for the case that already
            // logged before this fix -- deadline_exceeded specifically --
            // and added a distinct "kill-tree unconfirmed ..." tag for the
            // newly-covered gap (pass-count or settle-budget exhaustion
            // that ended without ever confirming an empty snapshot, and
            // without the overall deadline itself being hit).
            write_process_log(
                "kill-tree " + std::string(deadline_exceeded ? "deadline" : "unconfirmed")
                + " passes=" + std::to_string(result.passes) + " killed=" + std::to_string(result.killed)
                + " leftover=" + std::to_string(result.leftover_pids.size()));
        }

        return result;
    }

    namespace
    {
        // The ONE owner of a child's
        // stdin write end.
        //
        // Only this class's own worker thread ever calls WriteFile, so
        // cancellation (CancelSynchronousIo) targets a thread that does
        // nothing but stdin I/O -- never an HTTP/pool caller thread that may
        // already have moved on to unrelated I/O. Everything the worker can
        // touch (the pipe handle and the copied frame) lives in a
        // shared_ptr<State> the worker co-owns, so even the last-resort
        // detach (cancellation that never settles) cannot leave a thread
        // touching freed memory: no detached thread ever touches
        // AgentProcess or Impl.
        //
        // Locks: State::mutex guards pending/closed/done only and is never
        // held across WriteFile. lifecycle_mutex_ serialises close()'s join
        // (a timed lock, so concurrent closers stay bounded). Neither is
        // ever held while calling out of this class.
        class ProcessInputWriter
        {
            struct Request
            {
                std::string bytes;
                bool done = false;
                std::expected<void, Error> result;
            };
            struct State
            {
                explicit State(HANDLE handle) : pipe(handle) {}
                ~State()
                {
                    if (pipe != nullptr)
                    {
                        CloseHandle(pipe);
                    }
                }
                State(const State&) = delete;
                State& operator=(const State&) = delete;
                HANDLE pipe;
                std::mutex mutex;
                std::condition_variable cv;
                // At most one copied frame, INCLUDING the one in an active
                // OS write: a contending caller waits for the slot instead
                // of a second queue forming behind it.
                std::shared_ptr<Request> pending;
                bool closed = false; // no new frame may start: close(), deadline expiry or a failed write
                bool done = false;   // the worker has left its loop and closed the pipe
            };

            static constexpr auto kCloseSettleBound = std::chrono::seconds(2);

            std::shared_ptr<State> state_;
            std::thread worker_;
            std::timed_mutex lifecycle_mutex_;

        public:
            explicit ProcessInputWriter(HANDLE pipe) : state_(std::make_shared<State>(pipe))
            {
                worker_ = std::thread([state = state_] {
                    std::unique_lock<std::mutex> lock(state->mutex);
                    for (;;)
                    {
                        state->cv.wait(lock, [&] { return state->closed || state->pending != nullptr; });
                        if (state->closed)
                        {
                            break;
                        }
                        const std::shared_ptr<Request> request = state->pending;
                        lock.unlock();
                        DWORD written = 0;
                        const BOOL ok =
                            WriteFile(state->pipe, request->bytes.data(), static_cast<DWORD>(request->bytes.size()), &written, nullptr);
                        const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
                        lock.lock();
                        if (!ok || written != request->bytes.size())
                        {
                            request->result = std::unexpected(Error{.code = static_cast<int>(error),
                                .message = "AgentProcess::write_input: WriteFile failed or wrote a short count"});
                            // A failed/cancelled/short write may have left a
                            // partial frame in the pipe: nothing may follow it.
                            state->closed = true;
                        }
                        request->done = true;
                        state->pending.reset();
                        state->cv.notify_all();
                    }
                    // Close only after WriteFile has returned, never under it.
                    CloseHandle(state->pipe);
                    state->pipe = nullptr;
                    state->pending.reset();
                    state->done = true;
                    state->cv.notify_all();
                });
            }

            ~ProcessInputWriter()
            {
                if (!close() && worker_.joinable())
                {
                    write_process_log("agent-process stdin: cancellation did not settle within the bound; detaching the "
                                      "stdin writer with its own pipe and buffer");
                    // The worker's shared State owns everything it can
                    // touch; it releases the pipe/buffer itself if its I/O
                    // ever ends.
                    worker_.detach();
                }
            }

            ProcessInputWriter(const ProcessInputWriter&) = delete;
            ProcessInputWriter& operator=(const ProcessInputWriter&) = delete;

            std::expected<void, Error> write(const std::string& text, std::optional<std::chrono::steady_clock::time_point> deadline)
            {
                if (text.size() > MAXDWORD)
                {
                    return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: frame exceeds the DWORD write size"});
                }
                const std::shared_ptr<State> state = state_;
                std::unique_lock<std::mutex> lock(state->mutex);
                const auto wait = [&](auto ready) {
                    if (deadline)
                    {
                        return state->cv.wait_until(lock, *deadline, ready);
                    }
                    state->cv.wait(lock, ready);
                    return true;
                };
                const auto timed_out = [&]() -> std::expected<void, Error> {
                    state->closed = true;
                    state->cv.notify_all();
                    lock.unlock();
                    (void)close();
                    return std::unexpected(
                        Error{.code = 0, .message = "AgentProcess::write_input: deadline expired; stdin closed, delivery uncertain"});
                };
                if (deadline && std::chrono::steady_clock::now() >= *deadline)
                {
                    return timed_out();
                }
                if (!wait([&] { return state->closed || state->pending == nullptr; }))
                {
                    return timed_out();
                }
                if (state->closed)
                {
                    return std::unexpected(Error{.code = 0,
                        .message = "AgentProcess::write_input: stdin was already closed via close_input() (or a failed or expired write)"});
                }
                auto request = std::make_shared<Request>();
                request->bytes = text;
                // The slot may have freed on the deadline's edge, and copying
                // a large frame also spends budget: never START a late write.
                if (deadline && std::chrono::steady_clock::now() >= *deadline)
                {
                    return timed_out();
                }
                state->pending = request;
                state->cv.notify_all();
                if (!wait([&] { return state->closed || request->done; }))
                {
                    return timed_out();
                }
                if (request->done)
                {
                    return request->result;
                }
                return std::unexpected(
                    Error{.code = 0, .message = "AgentProcess::write_input: stdin closed during the write; delivery uncertain"});
            }

            // Idempotent. True once the worker has ended and been joined;
            // false if its I/O did not settle within kCloseSettleBound (new
            // writes are refused either way).
            bool close()
            {
                const auto deadline = std::chrono::steady_clock::now() + kCloseSettleBound;
                const std::shared_ptr<State> state = state_;
                // Mark closed BEFORE taking the lifecycle lock, so every
                // waiting writer wakes even while another close is still
                // waiting on the kernel.
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->closed = true;
                    state->cv.notify_all();
                }
                std::unique_lock<std::timed_mutex> lifecycle_lock(lifecycle_mutex_, std::defer_lock);
                if (!lifecycle_lock.try_lock_until(deadline))
                {
                    return false;
                }
                if (!worker_.joinable())
                {
                    return true;
                }
                std::unique_lock<std::mutex> lock(state->mutex);
                while (!state->done)
                {
                    // Retried: a cancel can race the worker between its
                    // closed check and actually entering WriteFile (a cancel
                    // before the call is a no-op).
                    CancelSynchronousIo(worker_.native_handle());
                    if (state->cv.wait_until(lock, (std::min)(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(10)),
                            [&] { return state->done; }))
                    {
                        break;
                    }
                    if (std::chrono::steady_clock::now() >= deadline)
                    {
                        return false;
                    }
                }
                lock.unlock();
                worker_.join();
                return true;
            }
        };
    } // namespace

    struct AgentProcess::Impl
    {
        PROCESS_INFORMATION process_info{};

        // non-null only when a test's spawn hook supplied a fake
        // (ProcessSeam.hpp): the public methods delegate to it and nothing
        // below is ever set.
        std::shared_ptr<ProcessBackend> backend;
        // The same object as `backend` when
        // the agent host owns the child: pid() then names the CHILD and the
        // job tracker answers from the host's PROCS (session_process rows).
        std::shared_ptr<AgentHostClient> host;

        // The Job Object TRACKER (see
        // AgentProcess::has_job_tracker()'s own header comment). nullptr when
        // creation/assignment failed at spawn(); closed in ~Impl() — closing
        // it never affects any member process (no limits are ever set).
        // job_mutex guards job_member_cache/job_persisted only (never held
        // across anything slower than a handful of per-member syscalls).
        HANDLE job = nullptr;
        std::mutex job_mutex;
        std::map<std::pair<long long, unsigned long long>, TrackedProcess> job_member_cache;
        std::set<std::pair<long long, unsigned long long>> job_persisted;
        // The job's completion port (a memory-limited spawn
        // only; nullptr otherwise; Platform::close_job_memory_port) and the
        // limit hits drained from it so far (memory_usage(); under job_mutex).
        void* memory_port = nullptr;
        std::vector<MemoryLimitHit> memory_hits;
        // The owned stdin writer (see
        // ProcessInputWriter above). Replaces the raw stdin_write handle and
        // the stdin_mutex that guarded it: write_input()/close_input() now
        // go through the writer, whose own lock is never held across
        // WriteFile, so close_input() can cancel a blocked write instead of
        // queueing behind it. Null only for a fake (backend) process.
        std::unique_ptr<ProcessInputWriter> input;
        HANDLE stdout_read = nullptr;
        // non-null only under spawn(..., separate_stderr=true).
        HANDLE stderr_read = nullptr;
        std::thread reader_thread;
        // Guards output_buffer and error_buffer -- both only
        // ever appended by the reader thread and drained by
        // read_output()/read_error().
        std::mutex output_mutex;
        std::string output_buffer;
        std::string error_buffer;
        // true while the bytes read_output() has handed
        // out so far end inside an unterminated line (guarded by
        // output_mutex). The adapter's synthesized transcript lines are only
        // appended on a line boundary, so one is never glued onto a partial
        // raw frame.
        bool output_mid_line = false;
        // stdout transport EOF (output_closed()); set by the
        // reader thread, possibly well before `exited`.
        std::atomic<bool> stdout_closed{false};
        // teardown's request to the separate-stderr polling
        // reader to stop (the merged-mode reader blocks in ReadFile and is
        // unblocked by CancelSynchronousIo/handle close as before).
        std::atomic<bool> stop_reader{false};
        std::atomic<bool> exited{false};
        std::atomic<int> exit_code{0};

        // Purely for this process's own lifecycle
        // logging (spawn/pipe-close/exit) — see spawn()'s own
        // `session_id_for_log` parameter comment. "unknown" (never left
        // empty) when a caller doesn't supply one, so every logged line
        // has the same shape.
        std::string session_id_for_log = "unknown";
        // A git/sccache helper -- its
        // lifecycle lines are counted, not logged (is_short_lived_helper).
        bool helper_lifecycle = false;

        // The spawn's protocol adapter, set
        // once before the reader thread starts and never reassigned. It
        // replaces the tip's supports_control_request_interrupt flag and its
        // control_response_mutex/cv/outcomes side channel: the reader thread
        // hands every stdout chunk to observe_control_output() (a leaf call
        // under the adapter's own lock) AFTER appending it to output_buffer,
        // so correlation still never races a destructive read_output()
        // drain. Null = no protocol interrupt (console helper only).
        std::shared_ptr<SessionHarness> control_harness;

        // wait()'s own bounded
        // replacement for an unconditional reader_thread.join() (see
        // wait()'s own comment below for the full contract this closes).
        // A separate mutex/cv from every other pair above on purpose, same
        // "one lock per genuinely separate piece of state" discipline this
        // struct already follows (output_mutex's own comment) —
        // this is reader-thread-lifecycle state, not output or control-
        // response state. Set exactly once, right before the reader
        // thread's lambda returns, after exit_code/exited are already
        // final (see that lambda's own ordering comment).
        std::mutex reader_done_mutex;
        std::condition_variable reader_done_cv;
        bool reader_done = false;

        // Verifier item (c) fix.
        // Returns true once the reader thread is confirmed finished
        // (either it was never running, or it joined successfully within
        // one of the bounded escalations below) — i.e. once it is SAFE
        // for the caller (AgentProcess::~AgentProcess(), and ONLY that
        // caller — see its own header comment for why the split from
        // ~Impl() below matters) to let ~Impl() run and free this
        // instance's memory normally.
        //
        // Returns false only in the genuinely-last-resort case: the
        // reader thread had to be reader_thread.detach()'d while still
        // possibly blocked inside ReadFile against members of *this*
        // instance (reader_done_mutex/cv, exit_code, exited, process_info,
        // session_id_for_log — see the reader lambda in spawn(), above).
        // In that case the caller must NOT let this Impl's memory be freed
        // at all: once ~Impl() itself starts running, the compiler-
        // generated epilogue destroys every member (reader_thread first,
        // in reverse declaration order) unconditionally when that function
        // returns — there is no way to return early from inside a
        // destructor's own body and skip that implicit member teardown.
        // The only way to guarantee a still-detached, still-running reader
        // thread can never touch FREED memory is to never invoke ~Impl()
        // on this instance at all — see AgentProcess::~AgentProcess()'s
        // own comment for the leak-instead-of-free path that requires.
        // This method itself cannot crash: every branch either confirms
        // the thread joined (safe to proceed) or detaches it (a
        // std::thread's own destructor calling std::terminate() on a still
        // -joinable thread is the only alternative to that, and detach()
        // is documented-safe to call at any time) and returns false so the
        // caller abandons the memory instead of freeing it.
        [[nodiscard]] bool terminate_and_join_reader_or_leak(std::chrono::milliseconds descendant_settle_budget)
        {
            stop_reader.store(true); // Ends a separate-stderr polling reader promptly
            // A running child left behind (e.g. the owner dropped the
            // AgentProcess without calling kill()) must not become an
            // orphaned zombie — terminate it here as the
            // last line of defense, then bound-join the reader thread,
            // which exits on its own once ReadFile sees the pipe close.
            //
            // A NONZERO descendant_settle_
            // budget here (unlike kill()'s own zero-budget fast-path call
            // site, above) — the exact same late-spawning-grandchild race
            // kill_descendant_tree's own header comment (ProcessSupervisor
            // .hpp) documents for Storage::stop_by_pid's last-resort path
            // can also reach THIS path: a Server/AgentSessionRegistry torn
            // down (or simply dropped) with a live session it never
            // explicitly stopped. AgentProcess::~AgentProcess() passes
            // 1000ms — enough settle time for teardown without making an
            // ordinary (no-grandchild) destruction pay real wall-clock for
            // budget it never needs (the settle loop below stops early,
            // see kill_descendant_tree's own comment on
            // kRequiredConsecutiveEmptyPolls).
            if (!exited.load() && process_info.hProcess != nullptr)
            {
                // Descendants first, same ordering/reasoning as kill()'s
                // own header comment above — best-effort, never by name.
                // passes this process's own live,
                // already-open handle as the root-identity anchor (fix
                // item 1) -- authoritative regardless of whether
                // process_info.dwProcessId itself gets reused by another
                // process during this same settle window.
                kill_descendant_tree(
                    static_cast<long long>(process_info.dwProcessId), descendant_settle_budget,
                    std::chrono::milliseconds(15000), /*skip_settle_if_confirmed_clean_immediately=*/false,
                    process_info.hProcess);
                TerminateProcess(process_info.hProcess, 1);
            }

            if (!reader_thread.joinable())
            {
                return true;
            }

            const auto wait_for_reader_done = [this](std::chrono::milliseconds bound) {
                std::unique_lock<std::mutex> lock(reader_done_mutex);
                return reader_done_cv.wait_for(lock, bound, [this] { return reader_done; });
            };

            // First escalation: exactly wait()'s own bounded-join pattern
            // (this file, below) — CancelSynchronousIo targets the reader
            // thread's own blocking ReadFile call directly, by thread
            // handle — NOT by closing stdout_read from THIS thread, which
            // Win32 does not document as safe while another thread has a
            // synchronous read blocked on that same handle. This is the
            // MS-documented way to unblock exactly that shape from a
            // different thread. Best-effort: a no-op (returns FALSE) if
            // the reader thread isn't actually blocked in a cancelable
            // wait right now — e.g. it already saw EOF and is on its way
            // to setting reader_done — which is fine, there's nothing to
            // cancel, and the wait_for below returns almost immediately.
            CancelSynchronousIo(reader_thread.native_handle());
            constexpr auto kFirstJoinBound = std::chrono::milliseconds(5000);
            if (wait_for_reader_done(kFirstJoinBound))
            {
                reader_thread.join();
                return true;
            }

            write_process_log(
                "agent-process teardown: reader_thread did not signal completion within "
                + std::to_string(kFirstJoinBound.count())
                + "ms of CancelSynchronousIo pid=" + std::to_string(process_info.dwProcessId)
                + " session=" + session_id_for_log + " -- escalating to closing the pipe read end");

            // Second escalation: CancelSynchronousIo is best-effort and
            // evidently didn't unblock it — force the read end of the
            // stdout pipe closed from THIS (the destructor-calling)
            // thread. By this point every other avenue already ran out and
            // root_pid plus every descendant this process could reach are
            // already terminated above; in practice, on Windows, a
            // ReadFile blocked on a pipe whose only other open handle to
            // the same end was just closed reliably fails (rather than
            // hanging) with ERROR_INVALID_HANDLE or
            // ERROR_OPERATION_ABORTED. The reader loop's own `while
            // (ReadFile(...) && bytes_read > 0)` condition (spawn()'s
            // reader lambda, above) already treats ANY ReadFile failure —
            // whichever error code — identically to a clean EOF, so no
            // extra branching is needed there for this to unblock it.
            if (stdout_read != nullptr)
            {
                CloseHandle(stdout_read);
                stdout_read = nullptr; // consumed here -- ~Impl()'s own handle-close tail must not double-close it.
            }

            constexpr auto kSecondJoinBound = std::chrono::milliseconds(2000);
            if (wait_for_reader_done(kSecondJoinBound))
            {
                reader_thread.join();
                return true;
            }

            // Genuinely last resort: even forcing the pipe closed didn't
            // unblock it within a further 2s of waiting — something is
            // wedged badly enough (a kernel-level stall, a debugger
            // attached, ...) that this method cannot responsibly keep
            // blocking the caller — transitively, whatever is tearing down
            // the owning Server/registry — any longer. detach() so the
            // std::thread object itself becomes destructible (a still-
            // joinable std::thread's own destructor calls std::terminate()
            // — detaching is the only alternative to that outright crash).
            // From here on the detached thread may go on touching this
            // instance's members for as long as it stays wedged, but
            // returning false tells the caller to abandon (never free)
            // this Impl's memory rather than let ~Impl() run — so there is
            // nothing for it to touch AFTER that memory becomes freed,
            // which is the only shape of hazard this method exists to
            // close off. See AgentProcess::~AgentProcess()'s own comment
            // for the leak it performs in response.
            reader_thread.detach();
            return false;
        }

        ~Impl()
        {
            // The kill_descendant_tree/
            // TerminateProcess last line of defense and the reader
            // thread's own bounded join-or-detach-and-leak escalation both
            // moved to terminate_and_join_reader_or_leak() above, called
            // by AgentProcess::~AgentProcess() BEFORE this destructor is
            // ever allowed to run (see that method's own comment on why:
            // once THIS destructor starts running, member teardown is no
            // longer skippable, so the rare leak path has to be decided
            // before it starts, not inside it). By the time this runs,
            // terminate_and_join_reader_or_leak() already returned true:
            // the reader thread (if it was ever running) is confirmed
            // joined, so closing the remaining handles below is safe —
            // nothing else touches them anymore.
            // stdin is owned (and already closed) by `input`.
            if (stdout_read != nullptr)
            {
                CloseHandle(stdout_read);
            }
            if (stderr_read != nullptr)
            {
                CloseHandle(stderr_read);
            }
            if (process_info.hProcess != nullptr)
            {
                CloseHandle(process_info.hProcess);
            }
            if (process_info.hThread != nullptr)
            {
                CloseHandle(process_info.hThread);
            }
            if (job != nullptr)
            {
                CloseHandle(job); // tracker only -- no KILL_ON_JOB_CLOSE, so this ends nothing.
            }
            Platform::close_job_memory_port(memory_port);
        }
    };

    AgentProcess::AgentProcess() = default;

    // Was `= default`. See
    // Impl::terminate_and_join_reader_or_leak()'s own header comment for
    // why this can no longer just let impl_'s unique_ptr destructor run
    // ~Impl() unconditionally: that method must run to completion FIRST,
    // strictly before ~Impl() (member teardown, then the free) is ever
    // allowed to start, so its rare false-return escape hatch (a still-
    // running detached reader thread) can abandon this Impl's memory
    // instead of freeing it out from under that thread.
    AgentProcess::~AgentProcess()
    {
        if (!impl_ || impl_->backend)
        {
            return; // A fake has no process, reader thread or handle to tear down
        }
        // Cancel any blocked stdin write first (bounded, 2 s),
        // even if reader teardown below later has to leak this Impl.
        if (impl_->input)
        {
            (void)impl_->input->close();
        }
        // 1000ms — see terminate_and_join_reader_or_leak()'s own comment
        // on why teardown specifically (unlike kill()'s ordinary fast
        // path) budgets a nonzero settle window for a late-spawning
        // grandchild.
        constexpr auto kDestructorDescendantSettleBudget = std::chrono::milliseconds(1000);
        if (!impl_->terminate_and_join_reader_or_leak(kDestructorDescendantSettleBudget))
        {
            write_process_log(
                "agent-process teardown: reader_thread had to be detached still possibly live -- deliberately "
                "leaking this AgentProcess::Impl pid=" + std::to_string(impl_->process_info.dwProcessId)
                + " session=" + impl_->session_id_for_log
                + " rather than freeing memory a running thread may still touch");
            impl_.release(); // never delete -- see terminate_and_join_reader_or_leak()'s own comment above.
            return;
        }
        // Safe: falls through to impl_'s own unique_ptr destructor at
        // scope exit, which runs ~Impl() to close the remaining handles.
    }

    std::expected<std::unique_ptr<AgentProcess>, Error> AgentProcess::spawn(
        const std::string& command_line, const std::filesystem::path& working_dir,
        const std::vector<std::pair<std::string, std::string>>& env_overrides, const std::string& session_id_for_log,
        bool supports_control_request_interrupt, const std::vector<std::string>& env_removals, bool separate_stderr,
        std::shared_ptr<SessionHarness> control_harness, Platform::ProcessPriority priority, const Platform::ProcessMemoryLimit& memory_limit)
    {
        // A test's spawn hook (ProcessSeam.hpp) answers first;
        // no hook installed is one atomic load and falls through unchanged.
        if (auto hooked = detail::try_spawn_via_hook(SpawnRequest{command_line, working_dir, env_overrides, session_id_for_log,
                supports_control_request_interrupt, env_removals, separate_stderr, control_harness, priority, memory_limit}))
        {
            if (!*hooked)
            {
                return std::unexpected(hooked->error());
            }
            if (**hooked == nullptr)
            {
                return std::unexpected(Error{.code = 0, .message = "AgentProcess::spawn: test spawn hook returned a null backend"});
            }
            auto fake = std::unique_ptr<AgentProcess>(new AgentProcess());
            fake->impl_ = std::make_unique<Impl>();
            fake->impl_->backend = std::move(**hooked);
            return fake;
        }

        // The host backend, when this is an
        // agent-session launch the switch covers (try_spawn_via_agent_host).
        // The command line goes to the host verbatim: it re-renders it
        // byte-identically (CommandSpec::from_command_line, verbatim quoting).
        // No launch scope (every non-agent spawn) = one thread-local read.
        // A spawn with a memory limit never goes to the host (it
        // sets no limit); only the build tool's web steps ask for one.
        if (AgentHostLaunchScope::current() != nullptr && !memory_limit.any())
        {
            Platform::CommandSpec host_command = Platform::CommandSpec::from_command_line(command_line);
            host_command.cwd = working_dir;
            host_command.env_overrides = env_overrides;
            host_command.env_removals = env_removals;
            host_command.separate_stderr = separate_stderr;
            if (auto hosted = try_spawn_via_agent_host(std::move(host_command), session_id_for_log, supports_control_request_interrupt, control_harness))
            {
                if (!*hosted)
                {
                    return std::unexpected(hosted->error());
                }
                auto agent = std::unique_ptr<AgentProcess>(new AgentProcess());
                agent->impl_ = std::make_unique<Impl>();
                agent->impl_->host = **hosted;
                agent->impl_->backend = std::move(**hosted);
                return agent;
            }
        }

        // This used to
        // call SetEnvironmentVariableW(NoDefaultCurrentDirectoryInExePath)
        // right here, on every single spawn — the exact per-call pattern
        // (paired with this function's own former live GetEnvironmentStringsW
        // a few lines below) that raced an unrelated concurrent spawn/git
        // call into inheriting a torn PATH. That variable is now set exactly once, by
        // EnvironmentSnapshot::ensure_initialized() (implicitly triggered
        // below via environment_block_without_serving_config's own call to
        // EnvironmentSnapshot::snapshot_entries(), and explicitly by
        // main.cpp at process start) — nothing left to do here.

        SECURITY_ATTRIBUTES pipe_attributes{};
        pipe_attributes.nLength = sizeof(pipe_attributes);
        pipe_attributes.bInheritHandle = TRUE;

        HANDLE stdout_read = nullptr;
        HANDLE stdout_write = nullptr;
        if (!CreatePipe(&stdout_read, &stdout_write, &pipe_attributes, 0))
        {
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::spawn: CreatePipe (stdout) failed"});
        }
        SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);

        // The optional separate
        // stderr pipe. Owns both ends on
        // every early return; the read end moves into Impl only after a
        // successful spawn, the child's write end is closed right after
        // CreateProcessW like the other child ends.
        struct ErrorPipe
        {
            HANDLE read = nullptr;
            HANDLE write = nullptr;
            ErrorPipe() = default;
            ErrorPipe(const ErrorPipe&) = delete;
            ErrorPipe& operator=(const ErrorPipe&) = delete;
            ~ErrorPipe()
            {
                if (read != nullptr)
                {
                    CloseHandle(read);
                }
                if (write != nullptr)
                {
                    CloseHandle(write);
                }
            }
        } error_pipe;
        if (separate_stderr
            && (!CreatePipe(&error_pipe.read, &error_pipe.write, &pipe_attributes, 0)
                || !SetHandleInformation(error_pipe.read, HANDLE_FLAG_INHERIT, 0)))
        {
            CloseHandle(stdout_read);
            CloseHandle(stdout_write);
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::spawn: CreatePipe (stderr) failed"});
        }

        // A system-default-sized pipe (nSize
        // 0, ~4 KiB on this platform) fills on the very first multi-KB
        // launch brief; the writer (queue_message -> write_input) then
        // blocks in WriteFile until the child drains it, which for a
        // freshly-spawned claude.exe can't happen until it finishes
        // booting its own MCP servers (a nested kaarne.exe DB open
        // included) — 1.1 s idle, 37-56 s measured under load.
        // 1 MiB comfortably clears the 64 KB brief this task's own
        // tests exercise with room to spare for real-world prompts,
        // without making a wedged child's eventual backlog unbounded.
        // Reader side (stdout_write/stdout_read above) is unchanged — this
        // is the write-blocking side only.
        constexpr DWORD kStdinPipeBufferBytes = 1 * 1024 * 1024;
        HANDLE stdin_read = nullptr;
        HANDLE stdin_write = nullptr;
        if (!CreatePipe(&stdin_read, &stdin_write, &pipe_attributes, kStdinPipeBufferBytes))
        {
            CloseHandle(stdout_read);
            CloseHandle(stdout_write);
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::spawn: CreatePipe (stdin) failed"});
        }
        SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0);

        // The child inherits exactly its
        // three std handles (PROC_THREAD_ATTRIBUTE_HANDLE_LIST), never every
        // inheritable handle kaarned holds at this instant -- without the list
        // a long-lived agent took a copy of a concurrent git call's stdout
        // write end and hung GitDiscovery's reader for hours. A
        // list that could not be built means no spawn at all (`started` is
        // false below, with its own error text).
        Platform::Win32::InheritOnlyStartup startup(stdin_read, stdout_write, separate_stderr ? error_pipe.write : stdout_write);

        // An agent-session harness -- the one launch an AgentHostLaunchScope
        // marks (AgentSessionRegistry::start()/restart(); a hosted launch returned above) -- starts on the private
        // agents desktop, so whatever window it or a descendant opens never reaches the user's screen. Every other
        // spawn (builds, git, probes, the interrupt helper) keeps this process's desktop.
        const wchar_t* agent_desktop = AgentHostLaunchScope::current() != nullptr ? agent_desktop_for_launch() : nullptr;
        startup.set_desktop(agent_desktop);

        PROCESS_INFORMATION process_info{};

        // Widen from UTF-8 the same way the rest of Kaarne's Windows entry
        // points do — MultiByteToWideChar
        // via a temporary std::wstring, not a hand-rolled conversion.
        int wide_len = MultiByteToWideChar(CP_UTF8, 0, command_line.c_str(), -1, nullptr, 0);
        std::vector<wchar_t> command_line_buffer(static_cast<std::size_t>(wide_len > 0 ? wide_len : 1));
        if (wide_len > 0)
        {
            MultiByteToWideChar(CP_UTF8, 0, command_line.c_str(), -1, command_line_buffer.data(), wide_len);
        }
        else
        {
            command_line_buffer[0] = L'\0';
        }

        std::wstring working_dir_wide = working_dir.wstring();

        // See environment_block_without_serving_config's own comment —
        // the child must not inherit THIS process's HTTP-serving config,
        // or the agent's own nested Kaarne MCP server boots as a second
        // HTTP server instead of speaking stdio.
        std::vector<wchar_t> environment = environment_block_without_serving_config(env_overrides, env_removals);

        // Instrumentation + guard, computed once per spawn right after the
        // block is built and BEFORE CreateProcessW ever sees it — catching
        // (and optionally refusing) a torn/stripped block at the earliest
        // possible point instead of baking it silently into a live child's
        // entire descendant tree. Skipped when `environment` is empty:
        // that shape means "no override needed, let CreateProcessW inherit
        // this process's own live environment directly" (lpEnvironment ==
        // nullptr below) — a pre-existing, intentional fallback (see
        // environment_block_without_serving_config's own comment), not a
        // stripped block to be suspicious of.
        int spawn_path_entries = 0;
        bool spawn_has_lib = false;
        bool spawn_has_systemroot = false;
        if (!environment.empty())
        {
            const auto path_value = find_env_block_entry_value(environment, L"PATH");
            const auto system_root_value = find_env_block_entry_value(environment, L"SystemRoot");
            const auto lib_value = find_env_block_entry_value(environment, L"LIB");

            spawn_path_entries = path_value ? count_non_empty_path_entries(*path_value) : 0;
            spawn_has_lib = lib_value.has_value() && !lib_value->empty();
            spawn_has_systemroot = system_root_value.has_value() && !system_root_value->empty();
            const bool has_system32 =
                path_value && system_root_value && path_contains_system_root_system32(*path_value, *system_root_value);

            constexpr int kMinSpawnPathEntries = 8;
            if (spawn_path_entries < kMinSpawnPathEntries || !has_system32)
            {
                if (!spawn_env_guard_disabled())
                {
                    write_process_log(
                        "spawn env-suspect session=" + (session_id_for_log.empty() ? "unknown" : session_id_for_log)
                        + " pathEntries=" + std::to_string(spawn_path_entries)
                        + " hasSystem32=" + (has_system32 ? "yes" : "no"));
                    CloseHandle(stdout_read);
                    CloseHandle(stdout_write);
                    CloseHandle(stdin_read);
                    CloseHandle(stdin_write);
                    return std::unexpected(Error{
                        .code = 0,
                        .message = "AgentProcess::spawn: refusing to spawn -- environment PATH looks stripped/torn "
                                   "(set KAARNE_SPAWN_ENV_GUARD=off to override)"});
                }
            }
        }

        // The per-process Job Object
        // TRACKER (AgentProcess::has_job_tracker()'s own header comment).
        // Unnamed and non-inheritable (lpJobAttributes nullptr), so no child
        // can inherit or reopen it. NO limits are set, on purpose:
        //  - no JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE — this is enumeration, not
        //    lifecycle control; a leaked/closed handle must never end a
        //    process (the tracker is chosen over kill-on-close).
        //  - no JOB_OBJECT_LIMIT_BREAKAWAY_OK — node/bun harnesses (claude
        //    included) put their own children in a libuv job with
        //    SILENT_BREAKAWAY_OK; with nested jobs a silent breakaway stops
        //    at the first job up the chain that does NOT permit breakaway.
        //    Ours not permitting it is exactly what keeps those grandchildren
        //    (git, its --detach'ed fsmonitor daemon, gradle, ...) tracked.
        //    Cost: a child that explicitly asks CREATE_BREAKAWAY_FROM_JOB
        //    gets ERROR_ACCESS_DENIED from CreateProcess — disclosed on the
        //    task, not papered over.
        // Best-effort throughout: a failure here only means "untracked",
        // never a failed spawn.
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (job == nullptr)
        {
            write_process_log(
                "agent-process job-tracker create-failed session="
                + (session_id_for_log.empty() ? std::string("unknown") : session_id_for_log)
                + " error=" + std::to_string(GetLastError()));
        }

        const BOOL started = startup.ok() && CreateProcessW(
            nullptr, // lpApplicationName — resolved from command_line's first token via PATH
            command_line_buffer.data(),
            nullptr, nullptr, // process/thread security attributes
            startup.inherit_handles(), // TRUE: the child inherits its pipe ends -- ONLY those (the handle list above)
            // CREATE_NEW_PROCESS_GROUP is deliberately not part of this flag
            // set: it would isolate interrupt()'s later
            // GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0) from kaarned itself,
            // but Windows deliberately excludes new process groups from a
            // console-wide CTRL_C_EVENT broadcast (dwProcessGroupId=0) —
            // adding this flag made every interrupt() call silently no-op,
            // the target never receiving the event at all. CREATE_NO_WINDOW ALONE
            // already gives this child its OWN distinct hidden console
            // (not shared with kaarned's), which is the actual isolation
            // mechanism interrupt()'s helper relies on (it AttachConsoles
            // to THIS specific child's console, not kaarned's) — the
            // process-group flag was solving a problem that console
            // separation had already solved, while breaking the one thing
            // it needed to still work. Do not re-add it without a live
            // re-verification, same discipline this file's own env-scrub
            // fix above was built under.
            // CREATE_SUSPENDED: only when there is a job to
            // join — the child must be in it BEFORE its first instruction,
            // or anything it spawns in that window is created outside the
            // tracker. Resumed unconditionally right below.
            // BELOW_NORMAL_PRIORITY_CLASS (WEBTEST-BROWSER-
            // FOOTPRINT): only when the caller asked for it (the build
            // tool's browser-scope webtest); every descendant that names no
            // class of its own inherits it. No flag at all otherwise.
            CREATE_NO_WINDOW | (environment.empty() ? 0 : CREATE_UNICODE_ENVIRONMENT) | (job != nullptr ? CREATE_SUSPENDED : 0)
                | (priority == Platform::ProcessPriority::below_normal ? BELOW_NORMAL_PRIORITY_CLASS : 0)
                | startup.creation_flags(),
            environment.empty() ? nullptr : environment.data(),
            working_dir_wide.empty() ? nullptr : working_dir_wide.c_str(),
            startup.startup_info(),
            &process_info);

        // The parent's own copies of the ends the CHILD owns — close them
        // regardless of success so a failed spawn doesn't leak handles.
        CloseHandle(stdout_write);
        CloseHandle(stdin_read);
        if (error_pipe.write != nullptr)
        {
            CloseHandle(error_pipe.write);
            error_pipe.write = nullptr;
        }

        if (!started)
        {
            CloseHandle(stdout_read);
            CloseHandle(stdin_write);
            if (job != nullptr)
            {
                CloseHandle(job);
            }
            return std::unexpected(Error{.code = 0,
                .message = startup.ok() ? std::string("AgentProcess::spawn: CreateProcessW failed")
                                        : "AgentProcess::spawn: handle-list attribute setup failed (error " + std::to_string(startup.error()) + ")"});
        }

        // The memory limit and its
        // completion port (Platform::apply_job_memory_limit), set on the job
        // while the child is still suspended, before it joins. Only for a spawn
        // that asked for one: an unlimited spawn makes no call at all, so its
        // job stays the bare tracker. A limited spawn is FAIL-CLOSED: when the
        // limit cannot be set (no job, the call or the assignment failed),
        // `memory_error` keeps the child suspended -- it never runs -- and it
        // is killed and the spawn fails (kMemoryLimitUnavailableMarker) once
        // the AgentProcess owning its handles exists, at the end of spawn().
        std::string memory_error;
        void* memory_port = nullptr;
        if (memory_limit.any())
        {
            memory_error = job != nullptr ? Platform::apply_job_memory_limit(job, memory_limit, memory_port) : "no job object";
        }
        if (job != nullptr)
        {
            // Nested jobs (Windows 8+) make this succeed even when kaarned
            // itself already runs inside some job (an IDE, a service host,
            // a test harness's own job); a failure just drops tracking.
            if (!AssignProcessToJobObject(job, process_info.hProcess))
            {
                write_process_log(
                    "agent-process job-tracker assign-failed pid=" + std::to_string(process_info.dwProcessId)
                    + " error=" + std::to_string(GetLastError()));
                CloseHandle(job);
                job = nullptr;
                if (memory_limit.any() && memory_error.empty())
                {
                    memory_error = "the job assignment failed";
                }
            }
            // ALWAYS resume — a child left suspended would hang forever with
            // its pipes open. If resume itself fails, the child can never run:
            // terminate it (our own just-created handle — exact identity) and
            // fail the spawn honestly.
            if (memory_error.empty() && ResumeThread(process_info.hThread) == static_cast<DWORD>(-1))
            {
                const DWORD resume_error = GetLastError();
                TerminateProcess(process_info.hProcess, 1);
                CloseHandle(process_info.hProcess);
                CloseHandle(process_info.hThread);
                CloseHandle(stdout_read);
                CloseHandle(stdin_write);
                if (job != nullptr)
                {
                    CloseHandle(job);
                }
                Platform::close_job_memory_port(memory_port);
                return std::unexpected(Error{
                    .code = 0,
                    .message = "AgentProcess::spawn: ResumeThread failed after job assignment (error "
                        + std::to_string(resume_error) + ")"});
            }
        }

        auto agent = std::unique_ptr<AgentProcess>(new AgentProcess());
        agent->impl_ = std::make_unique<Impl>();
        agent->impl_->process_info = process_info;
        agent->impl_->job = job;
        agent->impl_->memory_port = memory_port;
        agent->impl_->input = std::make_unique<ProcessInputWriter>(stdin_write);
        agent->impl_->stdout_read = stdout_read;
        agent->impl_->stderr_read = error_pipe.read;
        error_pipe.read = nullptr; // now owned by Impl
        agent->impl_->session_id_for_log = session_id_for_log.empty() ? "unknown" : session_id_for_log;
        // An explicit adapter wins; otherwise the legacy flag
        // selects a fresh Claude adapter (never shared across processes).
        agent->impl_->control_harness = control_harness
            ? std::move(control_harness)
            : (supports_control_request_interrupt ? make_claude_session_harness() : nullptr);

        // The FIRST of the three lifecycle events
        // this task's own forensic inventory found nothing logging at
        // all — see write_process_log's own comment.
        // A git/sccache helper's spawn and
        // spawn-env lines are counted instead (is_short_lived_helper).
        agent->impl_->helper_lifecycle = is_short_lived_helper(command_line);
        if (agent->impl_->helper_lifecycle)
        {
            AsyncLog::count_helper_lifecycle(AsyncLog::HelperEvent::spawn, agent->impl_->session_id_for_log);
            AsyncLog::count_helper_lifecycle(AsyncLog::HelperEvent::spawn_env, agent->impl_->session_id_for_log);
        }
        else
        {
            write_process_log(
                "agent-process spawn pid=" + std::to_string(process_info.dwProcessId)
                + " session=" + agent->impl_->session_id_for_log + (agent_desktop != nullptr ? " desktop=agents" : ""));
    
            // One line per spawn, values never logged
            // (byte counts and booleans only), so any future recurrence of a
            // stripped child environment is a one-line
            // diagnosis instead of a three-process-tree read.
            write_process_log(
                "spawn env pid=" + std::to_string(process_info.dwProcessId)
                + " blockBytes=" + std::to_string(environment.size() * sizeof(wchar_t))
                + " pathEntries=" + std::to_string(spawn_path_entries)
                + " lib=" + (spawn_has_lib ? "yes" : "no")
                + " systemroot=" + (spawn_has_systemroot ? "yes" : "no"));
        }

        // The background reader: read_output() must never block on the
        // child's own pace, so a dedicated thread drains the pipe into
        // output_buffer continuously — the ONLY thing that makes this a
        // real async primitive rather than GitDiscovery.cpp's own
        // wait-for-EOF-then-read-once shape (correct for a one-shot `git`
        // call, wrong for a session that streams for minutes).
        Impl* impl_ptr = agent->impl_.get();
        impl_ptr->reader_thread = std::thread([impl_ptr]() {
            char buffer[4096];
            DWORD bytes_read = 0;
            // Every stdout chunk lands in output_buffer FIRST (byte-for-byte,
            // so transcript persistence, the SSE relay and the frontend's
            // NDJSON reassembly are unaffected), and only then goes to the
            // spawn's protocol adapter, if any.
            // That adapter call replaces the in-line
            // control_response scan -- the adapter owns line framing, the
            // 1 MiB line cap and correlation against its outstanding ids. It
            // is a leaf call (its own lock only); nothing of Impl is locked.
            // An adapter may redact (and line-frame) what is
            // persisted; the adapter still observes the RAW chunk below.
            const auto persist_stdout = [impl_ptr](std::string_view chunk, bool final) {
                std::string filtered = impl_ptr->control_harness
                    ? impl_ptr->control_harness->filter_persisted_output(chunk, final)
                    : std::string(chunk);
                if (filtered.empty())
                {
                    return;
                }
                std::lock_guard<std::mutex> lock(impl_ptr->output_mutex);
                impl_ptr->output_buffer.append(filtered);
            };
            const auto deliver_stdout = [impl_ptr, &buffer, &persist_stdout](DWORD count) {
                persist_stdout(std::string_view(buffer, count), false);
                if (impl_ptr->control_harness)
                {
                    impl_ptr->control_harness->observe_control_output(std::string_view(buffer, count));
                }
            };
            if (impl_ptr->stderr_read == nullptr)
            {
                // Merged mode (the default): unchanged blocking read loop.
                while (ReadFile(impl_ptr->stdout_read, buffer, sizeof(buffer), &bytes_read, nullptr) && bytes_read > 0)
                {
                    deliver_stdout(bytes_read);
                }
            }
            else
            {
                // Separate mode: ONE reader services both pipes and never
                // blocks on either, peeking before every read, so a quiet
                // stdout cannot stall a child whose stderr pipe is full (or
                // the reverse). Exits when both pipes reached EOF, or when
                // teardown sets stop_reader.
                bool out_closed = false;
                bool err_closed = false;
                // Reads what is available from `pipe` into `buffer`: >0 bytes
                // read, 0 nothing yet, and sets `closed` on EOF/broken pipe.
                const auto read_available = [&buffer](HANDLE pipe, bool& closed) -> DWORD {
                    DWORD available = 0;
                    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
                    {
                        closed = true;
                        return 0;
                    }
                    if (available == 0)
                    {
                        return 0;
                    }
                    DWORD count = 0;
                    if (!ReadFile(pipe, buffer, (std::min)(available, static_cast<DWORD>(sizeof(buffer))), &count, nullptr) || count == 0)
                    {
                        closed = true;
                        return 0;
                    }
                    return count;
                };
                while (!impl_ptr->stop_reader.load())
                {
                    bool progressed = false;
                    if (!err_closed)
                    {
                        if (const DWORD count = read_available(impl_ptr->stderr_read, err_closed); count > 0)
                        {
                            std::lock_guard<std::mutex> lock(impl_ptr->output_mutex);
                            impl_ptr->error_buffer.append(buffer, count);
                            progressed = true;
                        }
                    }
                    if (!out_closed)
                    {
                        if (const DWORD count = read_available(impl_ptr->stdout_read, out_closed); count > 0)
                        {
                            deliver_stdout(count);
                            progressed = true;
                        }
                        else if (out_closed)
                        {
                            // Transport EOF on stdout, possibly long before the
                            // child (or its stderr) ends.
                            persist_stdout({}, true);
                            impl_ptr->stdout_closed.store(true);
                        }
                    }
                    if (out_closed && err_closed)
                    {
                        break;
                    }
                    if (!progressed)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                }
            }
            persist_stdout({}, true); // idempotent: flushes a withheld partial line at end of stream
            // ReadFile returning false/0 means the write end closed — the
            // child exited (or was killed). This
            // pipe-close is the SECOND lifecycle event, and used to be
            // completely silent (nothing about child lifecycle was logged
            // here).
            if (impl_ptr->helper_lifecycle)
            {
                AsyncLog::count_helper_lifecycle(AsyncLog::HelperEvent::pipe_closed, impl_ptr->session_id_for_log);
            }
            else
            {
                write_process_log(
                    "agent-process pipe-closed pid=" + std::to_string(impl_ptr->process_info.dwProcessId)
                    + " session=" + impl_ptr->session_id_for_log);
            }
            impl_ptr->stdout_closed.store(true); // output_closed() -- set before the exit wait below
            // Capture the exit code now, while hProcess is still
            // guaranteed valid.
            WaitForSingleObject(impl_ptr->process_info.hProcess, INFINITE);
            DWORD code = 1;
            GetExitCodeProcess(impl_ptr->process_info.hProcess, &code);
            impl_ptr->exit_code.store(static_cast<int>(code));
            impl_ptr->exited.store(true);
            // Third and last lifecycle event — logged AFTER exited is set
            // so a racing reader of the log never sees "exited" before the
            // atomic flag other threads poll actually flips.
            if (impl_ptr->helper_lifecycle)
            {
                AsyncLog::count_helper_lifecycle(AsyncLog::HelperEvent::exited, impl_ptr->session_id_for_log);
            }
            // A helper that died of an NTSTATUS (negative code, e.g.
            // 0xC0000142 at loader init) keeps its line: that is a fault.
            if (!impl_ptr->helper_lifecycle || static_cast<int>(code) < 0)
            {
                write_process_log(
                    "agent-process exited pid=" + std::to_string(impl_ptr->process_info.dwProcessId)
                    + " session=" + impl_ptr->session_id_for_log + " exitCode=" + std::to_string(static_cast<int>(code)));
            }
            // The very last thing this lambda does,
            // after exit_code/exited/the log line above are already final:
            // wakes any wait() bounding its own reader_thread.join() on
            // this instead of blocking on it unconditionally (see wait()'s
            // own comment). `reader_done` is flipped under reader_done_
            // mutex_ BEFORE notify_all() runs (even though notify_all()
            // itself is called just after releasing that lock, a standard,
            // safe ordering — a waiter's own wait_for always re-checks the
            // predicate under the same lock right before actually
            // blocking, so it can never miss a flip that already happened,
            // whether or not the notify itself is still pending) — see
            // reader_done_cv's own declaration comment on why this is a
            // separate mutex/cv from every other pair this struct already
            // has.
            {
                std::lock_guard<std::mutex> reader_done_lock(impl_ptr->reader_done_mutex);
                impl_ptr->reader_done = true;
            }
            impl_ptr->reader_done_cv.notify_all();
        });

        // The fail-closed end of a memory-limited spawn whose
        // limit could not be set (see `memory_error` above): its still-suspended
        // child is killed through the object that owns every handle, and the
        // spawn fails; the build tool maps the marker to memory-limit-unavailable.
        if (!memory_error.empty())
        {
            write_process_log("agent-process memory-limit failed pid=" + std::to_string(process_info.dwProcessId) + " " + memory_error);
            agent->kill();
            (void)agent->wait(5000);
            return std::unexpected(Error{.code = 0,
                .message = "AgentProcess::spawn: " + std::string(kMemoryLimitUnavailableMarker) + " (" + memory_error + ")"});
        }
        return agent;
    }

    std::string AgentProcess::read_output(std::optional<std::size_t> max_bytes)
    {
        if (impl_->backend)
        {
            return impl_->backend->read_output(max_bytes);
        }
        std::string out;
        {
            std::lock_guard<std::mutex> lock(impl_->output_mutex);
            if (!max_bytes.has_value() || impl_->output_buffer.size() <= *max_bytes)
            {
                // Whole-buffer fast path: also covers max_bytes >= size, so a
                // budgeted caller never pays the substr+erase cost below on a
                // tick that didn't actually need capping.
                out = std::move(impl_->output_buffer);
                impl_->output_buffer.clear();
            }
            else
            {
                // Capped path (see this
                // method's own header comment): hand back only a UTF-8-safe
                // prefix of `*max_bytes`, leave the rest (a trailing partial
                // character included, if the raw cutoff landed mid-character) in
                // output_buffer for the next call. The reader thread only ever
                // appends (never reads or truncates output_buffer itself), so
                // erasing a front slice here under the same output_mutex it
                // appends under is race-free.
                const std::size_t cut = utf8_safe_cut_point(impl_->output_buffer, *max_bytes);
                if (cut == 0)
                {
                    // Pathological: bytes [0, *max_bytes] are one unbroken run of
                    // UTF-8 continuation bytes with no lead byte to land on within
                    // budget (tiny budget, or a lead-byte run whose remaining
                    // bytes haven't arrived yet). There is no safe non-empty
                    // prefix to flush this tick. Flushing nothing -- instead of
                    // the raw unsafe cut, or looping/crashing -- is correct here:
                    // the reader thread keeps appending, so a later call (same or
                    // larger budget, more bytes now present) will find a boundary
                    // once the character's remaining bytes land. The caller's
                    // poll loop just sees an empty string, identical to "nothing
                    // new yet".
                    return {};
                }
                out = impl_->output_buffer.substr(0, cut);
                impl_->output_buffer.erase(0, cut);
                if (!out.empty())
                {
                    impl_->output_mid_line = out.back() != '\n';
                }
                return out; // a capped read never carries the adapter's lines
            }
            if (!out.empty())
            {
                impl_->output_mid_line = out.back() != '\n';
            }
            if (!impl_->control_harness || impl_->output_mid_line)
            {
                return out;
            }
        }
        // An adapter whose raw stdout is not stream-json
        // (Codex app-server JSON-RPC) hands back the Claude-shaped lines it
        // synthesized from that stdout, appended after the raw bytes -- but
        // only when the raw bytes end on a line boundary (checked above),
        // else the lines wait for the next read. Called outside
        // output_mutex: the adapter's lock is a leaf and the reader thread
        // takes it after releasing output_mutex too.
        out += impl_->control_harness->take_transcript_output();
        return out;
    }

    std::string AgentProcess::read_error()
    {
        if (impl_->backend)
        {
            return impl_->backend->read_error();
        }
        std::lock_guard<std::mutex> lock(impl_->output_mutex);
        std::string out = std::move(impl_->error_buffer);
        impl_->error_buffer.clear();
        return out;
    }

    bool AgentProcess::output_closed() const
    {
        if (impl_->backend)
        {
            return impl_->backend->output_closed();
        }
        return impl_->stdout_closed.load();
    }

    std::expected<void, Error> AgentProcess::write_input(
        const std::string& text, std::optional<std::chrono::steady_clock::time_point> deadline)
    {
        if (impl_->backend)
        {
            return impl_->backend->write_input(text, deadline);
        }
        if (impl_->exited.load())
        {
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: process has already exited"});
        }
        return impl_->input->write(text, deadline);
    }

    std::expected<void, Error> AgentProcess::close_input()
    {
        if (impl_->backend)
        {
            return impl_->backend->close_input();
        }
        // Idempotent, same convention as kill(): an already-closed stdin is
        // a no-op success.
        if (!impl_->input->close())
        {
            return std::unexpected(Error{.code = 0,
                .message = "AgentProcess::close_input: a blocked stdin write did not settle within 2 s of cancellation "
                           "(stdin refuses new writes)"});
        }
        return {};
    }

    ProcessStatus AgentProcess::status()
    {
        if (impl_->backend)
        {
            return impl_->backend->status();
        }
        if (impl_->exited.load())
        {
            return ProcessStatus::Exited;
        }
        return ProcessStatus::Running;
    }

    std::optional<long long> AgentProcess::pid() const
    {
        if (impl_->host)
        {
            return impl_->host->child_pid(); // The harness child the host owns (agent_session.os_pid)
        }
        if (impl_->backend)
        {
            return std::nullopt; // A fake never names a real pid (ProcessSeam.hpp)
        }
        return static_cast<long long>(impl_->process_info.dwProcessId);
    }

    // ===== Job Object tracker =====
    // A host-backed process's tracker is the host's (job_members() = its last PROCS_REPLY).
    bool AgentProcess::has_job_tracker() const { return impl_->job != nullptr || impl_->host != nullptr; }

    // See the header. The counters
    // are the kernel's own (Platform::read_job_memory: committed memory, kept
    // for every job whether or not a limit is set), so an unlimited job is
    // measured too. The port is drained without blocking.
    JobMemoryUsage AgentProcess::memory_usage()
    {
        if (impl_->backend)
        {
            return impl_->backend->memory_usage();
        }
        JobMemoryUsage usage;
        if (impl_->host)
        {
            return usage; // The host's job is not ours to read
        }
        std::lock_guard<std::mutex> lock(impl_->job_mutex);
        if (impl_->job == nullptr)
        {
            return usage;
        }
        if (impl_->memory_port != nullptr)
        {
            std::vector<Platform::JobMemoryLimitMessage> messages;
            Platform::drain_job_memory_limit_messages(impl_->memory_port, messages);
            for (const auto& message : messages)
            {
                if (impl_->memory_hits.size() < JobMemoryUsage::kMaxMemoryLimitHits)
                {
                    impl_->memory_hits.push_back(MemoryLimitHit{
                        .kind = message.job_wide ? MemoryLimitHit::Kind::job : MemoryLimitHit::Kind::process, .pid = message.pid});
                }
            }
        }
        usage.hits = impl_->memory_hits;
        const Platform::JobMemoryReadout readout = Platform::read_job_memory(impl_->job);
        if (!readout.ok)
        {
            return usage;
        }
        usage.supported = true;
        usage.peak_process_bytes = readout.peak_process_bytes;
        usage.peak_job_bytes = readout.peak_job_bytes;
        usage.limit = readout.limit;
        return usage;
    }

    bool AgentProcess::has_root_exited() const
    {
        if (impl_->backend)
        {
            return impl_->backend->has_root_exited();
        }
        return impl_->process_info.hProcess != nullptr && WaitForSingleObject(impl_->process_info.hProcess, 0) == WAIT_OBJECT_0;
    }

    std::vector<TrackedProcess> AgentProcess::job_members()
    {
        if (impl_->host)
        {
            // The host's last PROCS_REPLY (polled by the client's reader thread; memory only).
            return tracked_from_host_procs(impl_->host->cached_procs());
        }
        std::lock_guard<std::mutex> lock(impl_->job_mutex);
        std::vector<TrackedProcess> members;
        if (impl_->job == nullptr)
        {
            return members;
        }
        const auto pids = query_job_pids(impl_->job);
        std::optional<std::unordered_map<DWORD, ToolhelpEntry>> table; // lazily, only for a never-seen member
        std::set<std::pair<long long, unsigned long long>> live_keys;
        for (DWORD pid : pids)
        {
            HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (handle == nullptr)
            {
                continue; // exited between the list and here.
            }
            // Re-prove membership on the handle itself: the pid could have
            // been reused between QueryInformationJobObject and OpenProcess.
            BOOL in_job = FALSE;
            FILETIME creation{}, exit_time{}, kernel{}, user{};
            const bool usable = IsProcessInJob(handle, impl_->job, &in_job) && in_job && handle_still_active(handle)
                && GetProcessTimes(handle, &creation, &exit_time, &kernel, &user);
            if (!usable)
            {
                CloseHandle(handle);
                continue;
            }
            const auto key = std::make_pair(static_cast<long long>(pid), filetime_to_u64(creation));
            auto cached = impl_->job_member_cache.find(key);
            if (cached == impl_->job_member_cache.end())
            {
                TrackedProcess record;
                record.pid = key.first;
                (void)fill_identity_from_handle(handle, record, /*want_command_line=*/true);
                record.start_time = key.second;
                if (!table)
                {
                    table = snapshot_process_table();
                }
                if (auto it = table->find(pid); it != table->end())
                {
                    record.parent_pid = static_cast<long long>(it->second.parent_pid);
                    if (record.image.empty())
                    {
                        record.image = narrow_utf8_best_effort(it->second.exe);
                    }
                }
                cached = impl_->job_member_cache.emplace(key, std::move(record)).first;
            }
            CloseHandle(handle);
            live_keys.insert(key);
            // Console hosts are the console subsystem's plumbing, not work a
            // session started: they exit on their own with their last client
            // (same policy as is_console_host_image's own comment).
            if (is_console_host_image(utf8_basename_wide(cached->second.image).c_str()))
            {
                continue;
            }
            members.push_back(cached->second);
        }
        // Bound the caches to what is alive now: a (pid, start_time) that
        // left the job is dead and can never come back.
        std::erase_if(impl_->job_member_cache, [&](const auto& entry) { return !live_keys.contains(entry.first); });
        std::erase_if(impl_->job_persisted, [&](const auto& key) { return !live_keys.contains(key); });
        return members;
    }

    std::vector<TrackedProcess> AgentProcess::unpersisted_job_members()
    {
        auto members = job_members();
        std::lock_guard<std::mutex> lock(impl_->job_mutex);
        std::erase_if(members, [&](const TrackedProcess& record) {
            return impl_->job_persisted.contains(std::make_pair(record.pid, record.start_time));
        });
        return members;
    }

    void AgentProcess::mark_job_members_persisted(const std::vector<TrackedProcess>& records)
    {
        std::lock_guard<std::mutex> lock(impl_->job_mutex);
        for (const auto& record : records)
        {
            impl_->job_persisted.insert(std::make_pair(record.pid, record.start_time));
        }
    }

    TerminateTrackedResult AgentProcess::terminate_job_members()
    {
        TerminateTrackedResult result;
        std::lock_guard<std::mutex> lock(impl_->job_mutex);
        if (impl_->job == nullptr)
        {
            return result;
        }
        // A member can spawn a new child while we're killing its siblings;
        // re-list until a pass kills nothing new, bounded like
        // kill_descendant_tree's own kMaxDescendantPasses.
        constexpr int kMaxJobPasses = 3;
        std::set<DWORD> handled;
        for (int pass = 0; pass < kMaxJobPasses; ++pass)
        {
            int killed_this_pass = 0;
            // One table per pass, taken (lazily) after this pass's member list.
            SharedServerAncestry ancestry;
            for (DWORD pid : query_job_pids(impl_->job))
            {
                if (handled.contains(pid))
                {
                    continue;
                }
                HANDLE handle = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                if (handle == nullptr)
                {
                    ++result.gone;
                    continue;
                }
                // Kernel identity on the SAME handle we'd terminate: a pid
                // reused between the list and OpenProcess is not in our job.
                BOOL in_job = FALSE;
                if (!IsProcessInJob(handle, impl_->job, &in_job) || !in_job)
                {
                    CloseHandle(handle);
                    ++result.mismatch;
                    continue;
                }
                if (!handle_still_active(handle))
                {
                    CloseHandle(handle);
                    ++result.gone;
                    continue;
                }
                const std::wstring image = query_image_path(handle);
                if (is_console_host_image(image_basename(image).c_str()))
                {
                    CloseHandle(handle); // exits with its last client -- see job_members().
                    handled.insert(pid);
                    continue;
                }
                // Also a compiler the shared sccache server runs (for ANY session's build) --
                // the server's work, not this session's; ending it fails that build with a bare exit 1. The
                // start token is read by pid: the handle held open here keeps that pid from being reused.
                const bool never_kill = is_never_kill_tracked(pid, handle, image);
                const auto server = never_kill
                    ? std::optional<long long>()
                    : ancestry.server_of(static_cast<long long>(pid), Platform::start_token(static_cast<long long>(pid)).value_or(0));
                if (never_kill || server)
                {
                    CloseHandle(handle);
                    handled.insert(pid);
                    ++result.refused;
                    write_process_log(
                        "tracked-kill refused pid=" + std::to_string(pid) + " image=" + narrow_utf8_best_effort(image)
                        + (server ? " reason=shared-server-descendant server=" + std::to_string(*server) : std::string(" reason=never-kill-image"))
                        + " session=" + impl_->session_id_for_log);
                    continue;
                }
                std::string command_line = query_command_line(handle); // read before the kill
                if (TerminateProcess(handle, 1))
                {
                    ++result.killed;
                    ++killed_this_pass;
                    result.killed_pids.push_back(static_cast<long long>(pid));
                    write_process_log(
                        "tracked-kill job-member pid=" + std::to_string(pid) + " image=" + narrow_utf8_best_effort(image)
                        + " session=" + impl_->session_id_for_log);
                    note_ended_process(static_cast<long long>(pid), narrow_utf8_best_effort(image), std::move(command_line),
                        impl_->session_id_for_log);
                }
                handled.insert(pid);
                CloseHandle(handle);
            }
            if (killed_this_pass == 0)
            {
                break;
            }
        }
        return result;
    }
    // ===== end Job Object tracker =====

    void AgentProcess::kill()
    {
        if (impl_->backend)
        {
            impl_->backend->kill();
            return;
        }
        if (impl_->exited.load())
        {
            return;
        }
        // Descendants FIRST (see this method's own header comment)
        // — a grandchild (e.g. the real command `cmd /c <command>`
        // launches) can hold this process's own stdout pipe write end open
        // via Windows' bInheritHandles=TRUE handle duplication, so it must
        // be terminated too or the reader thread's EOF never arrives.
        // Exact PIDs from a fresh snapshot only, each opened and
        // terminated individually — never by image name (this codebase's
        // standing PID-only-kill rule).
        //
        // One snapshot+
        // terminate pass alone leaves a window open: a grandchild spawned
        // by an already-snapshotted descendant AFTER
        // CreateToolhelp32Snapshot but BEFORE the terminate calls below
        // finish is invisible to that pass and survives it. Re-snapshot
        // and re-terminate until a fresh snapshot finds nothing left alive
        // under this process, bounded to kMaxDescendantPasses so a
        // descendant this process can never gain PROCESS_TERMINATE on (a
        // permissions boundary), or one that keeps forking, can't hang
        // this method — best-effort, same tolerance the rest of this
        // method already has for a failed OpenProcess/snapshot.
        //
        // The loop itself now lives in
        // kill_descendant_tree (this file, above), shared with
        // Storage::stop_by_pid's own last-resort pid-only path — see that
        // free function's own header comment (ProcessSupervisor.hpp) for
        // why.
        //
        // kill() also carries ~AgentProcess()'s own 1000ms descendant settle
        // budget, so a descendant (re)spawned by the harness DURING the kill
        // (e.g. a respawned sidecar) is caught here too, not just at
        // teardown. That makes this call take up to ~1000ms of real
        // wall-clock time instead of microseconds, which is only safe because
        // of the pinning described below. A call chain
        // (AgentSessionRegistry::stop(), AgentSessionRegistry.cpp) that held
        // a RAW `AgentProcess*` obtained from find() (which only locked the
        // registry's own mutex_ for the lookup itself, then released it)
        // across close_input()+kill() could race the background drain
        // thread's own reap (ToolsOrchestrator.cpp's drain_and_reap_sessions,
        // ~2s tick, erases sessions it finds Exited) against
        // AgentSessionRegistry::erase() for the SAME session_id while kill()
        // was still running on it, destroying the AgentProcess (and that
        // pointer) out from under this call -- a use-after-free that is only
        // practically reachable once kill()'s own duration is long enough to
        // make the race window observable.
        //
        // AgentSessionRegistry::
        // find() (AgentSessionRegistry.hpp/.cpp) hands out a PINNED
        // `shared_ptr<AgentProcess>` instead of a raw pointer — erase()
        // only ever drops the registry MAP's own reference, so a caller
        // still holding a copy (stop(), mid this exact kill() call) keeps
        // the object alive for as long as it needs it, no matter how long
        // this call now takes. That closes the race described above,
        // so it is safe for kill()'s own duration to be this long.
        //
        // skip_settle_if_confirmed_clean_
        // immediately=true here -- see kill_descendant_tree's own
        // ProcessSupervisor.hpp header comment for the full reasoning.
        // Short version: THIS call site's own settle window exists to
        // catch a descendant that's already present (or actively being
        // replaced) when kill() runs, e.g. the harness-respawned sidecar
        // case -- not to wait out a root that never had any
        // descendant at all, which is the common case for every stand-in
        // process the test suite spawns and costs ~90s of suite time for
        // nothing. Every OTHER caller of
        // kill_descendant_tree (Storage::stop_by_pid's own last-resort
        // path) is unaffected -- this parameter defaults to false there.
        // This call passes this process's own live, already-open
        // handle as the root-identity anchor -- immune to
        // impl_->process_info.dwProcessId itself being reused by another
        // process if root exits on its own partway through this call's own
        // settle window, before the explicit TerminateProcess below runs.
        constexpr auto kKillDescendantSettleBudget = std::chrono::milliseconds(1000);
        kill_descendant_tree(static_cast<long long>(impl_->process_info.dwProcessId), kKillDescendantSettleBudget,
            std::chrono::milliseconds(15000), /*skip_settle_if_confirmed_clean_immediately=*/true,
            impl_->process_info.hProcess);
        TerminateProcess(impl_->process_info.hProcess, 1);
        // Everything this process ever
        // started that is STILL alive in its Job Object tracker — in
        // particular a `--detach`ed daemon (git fsmonitor--daemon, gradle)
        // whose intermediate parent already exited, so the parent-pid walk
        // above can no longer reach it. Each kill is proven on the handle it
        // terminates (IsProcessInJob) — never by pid alone, never by name.
        // It must run HERE, before any caller's wait-for-exit: such an
        // orphan usually inherited this child's stdout pipe write end
        // (cmd/git spawn with bInheritHandles=TRUE), and until it dies the
        // reader thread never sees EOF, so status() would stay Running and
        // AgentSessionRegistry::stop()'s bound wait would time out.
        (void)terminate_job_members();
        // The reader thread's own ReadFile loop unblocks once the pipe
        // closes on process exit and sets `exited` itself — no need to
        // set it here too, avoiding a race between two writers of the
        // same flag.
    }

    std::expected<InterruptOutcome, Error> AgentProcess::interrupt(InterruptFallback fallback)
    {
        if (impl_->backend)
        {
            return impl_->backend->interrupt(fallback);
        }
        if (impl_->exited.load())
        {
            // See InterruptMechanism::AlreadyExited's own comment — this is
            // deliberately NOT ControlRequest, even though nothing failed:
            // a caller's own post-interrupt "is the process still alive?"
            // check must still run after this outcome, same as before this
            // task existed.
            return InterruptOutcome{.mechanism = InterruptMechanism::AlreadyExited};
        }

        if (impl_->control_harness)
        {
            // The adapter owns the frame, the id and the reply
            // parsing; this layer owns the write, the 3000 ms bound and the
            // fallback policy, unchanged.
            auto request = impl_->control_harness->begin_interrupt();
            if (!request)
            {
                write_process_log(
                    "agent-process interrupt-control-request pid=" + std::to_string(impl_->process_info.dwProcessId)
                    + " session=" + impl_->session_id_for_log + " outcome=adapter_refused");
                return std::unexpected(request.error()); // never the console helper: the adapter refused to encode one
            }
            const auto sent = write_input(request->wire);
            const InterruptAcknowledgement acknowledgement = sent
                ? await_interrupt_acknowledgement(*request, std::chrono::milliseconds(kControlResponseWaitMs))
                : InterruptAcknowledgement::Unknown;
            // Every path abandons: a no-op once answered, and it keeps the
            // adapter's pending map bounded (and a late reply inert).
            impl_->control_harness->abandon_interrupt(request->id);
            if (sent)
            {
                if (auto mapped = interrupt_outcome_for(acknowledgement))
                {
                    write_process_log(
                        "agent-process interrupt-control-request pid=" + std::to_string(impl_->process_info.dwProcessId)
                        + " session=" + impl_->session_id_for_log + " outcome=" + (mapped->has_value() ? "success" : "error_response"));
                    return std::move(*mapped);
                }
                write_process_log(
                    "agent-process interrupt-control-request pid=" + std::to_string(impl_->process_info.dwProcessId)
                    + " session=" + impl_->session_id_for_log + " outcome=timeout_fallback_to_console_helper");
            }
            else
            {
                write_process_log(
                    "agent-process interrupt-control-request pid=" + std::to_string(impl_->process_info.dwProcessId)
                    + " session=" + impl_->session_id_for_log + " outcome=write_failed_fallback_to_console_helper");
            }
            // Falls through to the console-helper fallback below — either
            // the stdin write failed, or no acknowledgement arrived within
            // the bound (or the adapter could not tell).
            if (fallback == InterruptFallback::None)
            {
                // A lead interrupt is harness-level only
                // (InterruptFallback's own comment): report the miss
                // instead of reaching for the console Ctrl+C dance.
                return std::unexpected(Error{
                    .code = 0,
                    .message = "AgentProcess::interrupt: the harness did not acknowledge the control_request within "
                        + std::to_string(kControlResponseWaitMs) + "ms (console-helper fallback disabled for this caller)"});
            }
        }
        else if (fallback == InterruptFallback::None)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "AgentProcess::interrupt: this harness was not spawned with stream-json control_request support "
                           "(console-helper fallback disabled for this caller)"});
        }

        if (!run_interrupt_helper(impl_->process_info.dwProcessId))
        {
            return std::unexpected(
                Error{.code = 0,
                    .message = "AgentProcess::interrupt: " + interrupt_helper_file_text(interrupt_helper_dir()) + " failed or was not found"});
        }
        return InterruptOutcome{.mechanism = InterruptMechanism::ConsoleHelper};
    }

    std::optional<int> AgentProcess::wait(std::optional<int> timeout_ms, std::source_location caller)
    {
        if (impl_->backend)
        {
            return impl_->backend->wait(timeout_ms);
        }
        // See this method's own header
        // comment. Budget = the caller's own bound + kReaderJoinBound's 5 s
        // (the second bounded wait further down), so a span only turns
        // overdue when a bound this method promises was NOT honoured.
        std::optional<Storage::ScopedSlowIoSpan> slow_io_span;
        if (!timeout_ms || *timeout_ms > 0)
        {
            const std::string& session = impl_->session_id_for_log;
            slow_io_span.emplace(
                "AgentProcess::wait pid=" + std::to_string(impl_->process_info.dwProcessId)
                    + " session=" + (session.empty() ? std::string("unknown") : session)
                    + " timeoutMs=" + (timeout_ms ? std::to_string(*timeout_ms) : std::string("infinite")),
                timeout_ms ? std::chrono::milliseconds(*timeout_ms) + std::chrono::milliseconds(5000) : std::chrono::milliseconds(0),
                Storage::CallSiteLabel(Storage::format_source_location(caller)));
        }

        const DWORD win_timeout = timeout_ms ? static_cast<DWORD>(*timeout_ms) : INFINITE;
        const DWORD result = WaitForSingleObject(impl_->process_info.hProcess, win_timeout);
        if (result != WAIT_OBJECT_0)
        {
            return std::nullopt; // timed out (or an error — treated the same: not exited yet)
        }
        // Ensure the reader thread has finished draining/updating
        // exit_code before we hand it back — WaitForSingleObject on the
        // process handle can return before the reader thread's own wait
        // (on the same handle) has woken up and stored the code.
        //
        // This used to be an
        // unconditional `reader_thread.join()` here, with no ceiling of
        // its own at all. The process handle above is already confirmed
        // signaled by this point, so ordinarily the reader thread's own
        // remaining work (noticing that same signaled handle and storing
        // exit_code — see the reader lambda's own WaitForSingleObject
        // call, above) finishes within microseconds — but "ordinarily
        // fast" was never actually the same promise as "bounded", and
        // wait()'s own header comment promises callers it RETURNS, not
        // that it happens to return quickly today. This now waits on
        // reader_done_cv for a fixed, generous ceiling instead of
        // blocking on join() with nothing bounding it.
        //
        // Root-cause note: this bound does not, on
        // its own, fix the real SIGSEGV (a
        // concurrent AgentSessionRegistry reap destroying this whole
        // AgentProcess mid-call, which is fixed separately: the actual
        // use-after-free) — an unbounded join would just be one slow way
        // to eventually observe that same use of already-freed memory.
        // This closes a real, independent gap on its own merits: today, a
        // reader thread wedged on anything other than the handle above (a
        // future bug, not this one) would make EVERY caller's wait() hang
        // forever, no matter how small a `timeout_ms` they asked for —
        // silently breaking the one promise this method's own signature
        // makes.
        if (impl_->reader_thread.joinable())
        {
            constexpr auto kReaderJoinBound = std::chrono::milliseconds(5000);
            std::unique_lock<std::mutex> reader_done_lock(impl_->reader_done_mutex);
            const bool reader_finished =
                impl_->reader_done_cv.wait_for(reader_done_lock, kReaderJoinBound, [&] { return impl_->reader_done; });
            reader_done_lock.unlock();
            if (reader_finished)
            {
                // The reader thread has already stored exit_code and is at
                // (or immediately past) the very last line of its own
                // lambda — this join() is expected to return essentially
                // immediately, not a second unbounded wait reintroducing
                // the exact gap this block exists to close.
                impl_->reader_thread.join();
            }
            else
            {
                // The reader thread never signaled within the bound above
                // — see this block's own comment on how unlikely that is
                // in practice. Deliberately does NOT join() here: joining
                // a thread that hasn't finished would just reintroduce the
                // unbounded block this whole path exists to prevent.
                // exit_code.load() below returns whatever snapshot is
                // available (possibly still its 0 default, since the
                // reader thread stores it before signaling) rather than
                // this call blocking forever — logged so the anomaly is
                // observable, not silent. The thread itself stays
                // joinable; ~Impl's own join (this file, above) is this
                // codebase's existing last-resort for a joinable thread at
                // teardown, unchanged by this task.
                write_process_log(
                    "agent-process wait: reader_thread did not signal completion within " +
                    std::to_string(kReaderJoinBound.count()) +
                    "ms of the process handle signaling pid=" + std::to_string(impl_->process_info.dwProcessId) +
                    " session=" + impl_->session_id_for_log);
            }
        }
        return impl_->exit_code.load();
    }
#else
    // =====================================================================================================
    // The POSIX AgentProcess, built ONLY on the Platform seam
    // (Platform::ChildProcess for spawn/pipes/reader/stdin/wait/containment, Platform::ProcessTable for identity
    // and the identity-guarded signal) and the portable StopPolicy. Nothing in this arm calls an OS API
    // directly. Behaviour mirrors the Windows arm above, contract by contract (ProcessSupervisor.hpp); the
    // differences are disclosed where they occur:
    //   * containment = a cgroup v2 leaf when this process has a delegated cgroup, else the process group +
    //     PR_SET_PDEATHSIG -- the Windows Job Object tracker's counterpart;
    //   * the console-helper interrupt fallback is SIGINT to the direct child (still reported as
    //     InterruptMechanism::ConsoleHelper: same caller consequences, no helper process involved);
    //   * an exit by signal reports 128 + signal as the exit code (Windows' TerminateProcess reports 1).
    // Every stop goes through Platform::signal_process (pid + start token proven on the object signalled)
    // after StopPolicy's refusal lists -- never a name, never a blind group kill.
    // =====================================================================================================
    namespace
    {
        // Same shared server.log line writer as the Windows arm (duplicated, three lines, on purpose: that
        // one lives inside the Windows arm's own anonymous namespace).
        void write_process_log(std::string_view line)
        {
            kaarne::append_server_log_line(line);
        }

        // Same rule as the Windows arm's utf8_safe_cut_point (read_output's capped path).
        [[nodiscard]] std::size_t utf8_safe_cut_point(std::string_view s, std::size_t max_bytes)
        {
            std::size_t cut = max_bytes;
            while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
            {
                --cut;
            }
            return cut;
        }

        // Same bound as the Windows arm.
        constexpr int kControlResponseWaitMs = 3000;

        std::atomic<long long> g_slow_descendant_enumeration_ms_for_test{0};
        std::atomic<long long> g_inject_fake_leftover_pid_for_test{0};
        std::atomic<long long> g_fake_reuse_pid_for_test{0};
        std::atomic<long long> g_fake_reuse_creation_time_for_test{0};
        std::atomic<int> g_fake_reuse_real_calls_remaining_for_test{0};
        std::atomic<long long> g_fake_victim_reuse_pid_for_test{0};
        std::atomic<long long> g_fake_victim_reuse_creation_time_for_test{0};
        std::atomic<int> g_fake_victim_reuse_real_calls_remaining_for_test{0};

        // The root's start token, through the KILL-TREE-PIDREUSE root seam (same counting as Windows).
        [[nodiscard]] std::optional<unsigned long long> root_token_with_seam(long long pid)
        {
            if (const auto fake_pid = g_fake_reuse_pid_for_test.load(); fake_pid != 0 && fake_pid == pid)
            {
                if (g_fake_reuse_real_calls_remaining_for_test.fetch_sub(1) <= 0)
                {
                    g_fake_reuse_real_calls_remaining_for_test.store(0);
                    return static_cast<unsigned long long>(g_fake_reuse_creation_time_for_test.load());
                }
            }
            return Platform::start_token(pid);
        }

        // A victim's live identity, through the KILL-TREE-PIDREUSE-2 victim seam (image stays genuine).
        [[nodiscard]] std::optional<Platform::ProcessInfo> victim_identity_with_seam(long long pid)
        {
            auto info = Platform::query_process(pid, false);
            if (!info)
            {
                return info;
            }
            if (const auto fake_pid = g_fake_victim_reuse_pid_for_test.load(); fake_pid != 0 && fake_pid == pid)
            {
                if (g_fake_victim_reuse_real_calls_remaining_for_test.fetch_sub(1) <= 0)
                {
                    g_fake_victim_reuse_real_calls_remaining_for_test.store(0);
                    info->start_token = static_cast<unsigned long long>(g_fake_victim_reuse_creation_time_for_test.load());
                }
            }
            return info;
        }

        // KILL-HOST-GUARD's daemon identity (pid + start token from <kaarne_home_dir()>/daemon-process.json),
        // the POSIX twin of the Windows arm's read_daemon_identity. Tolerant: missing/malformed = none.
        struct DaemonIdentity
        {
            long long pid = 0;
            unsigned long long start_token = 0;
        };

        [[nodiscard]] std::optional<DaemonIdentity> read_daemon_identity()
        {
            std::ifstream in(kaarne_home_dir() / "daemon-process.json", std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            const auto json = nlohmann::json::parse(buffer.str(), nullptr, false);
            if (json.is_discarded() || !json.is_object())
            {
                return std::nullopt;
            }
            const auto pid = json.find("pid");
            const auto created = json.find("creationTime");
            if (pid == json.end() || !pid->is_number_unsigned() || created == json.end() || !created->is_number_unsigned())
            {
                return std::nullopt;
            }
            return DaemonIdentity{pid->get<long long>(), created->get<unsigned long long>()};
        }

        // Why a candidate must never be stopped, or empty when it may be. Same refusals as the Windows
        // arm's is_never_kill_tracked + kill-tree floor: this process, the hard-blocked floor, a shared build
        // server, and the live daemon by identity.
        [[nodiscard]] std::string never_stop_reason(long long pid, unsigned long long token, const std::string& image)
        {
            if (pid == Platform::current_pid())
            {
                return "self";
            }
            if (StopPolicy::is_hard_blocked_image(image))
            {
                return "hard-blocked-image";
            }
            if (StopPolicy::is_shared_server_image(image))
            {
                return "shared-server-image";
            }
            if (const auto daemon = read_daemon_identity(); daemon && daemon->pid == pid && daemon->start_token == token && token != 0)
            {
                return "live-daemon";
            }
            return {};
        }

        // Every live descendant of each (pid, token) root in `snapshot`, by the same lineage rule as Windows
        // (walk_descendants_by_lineage: a child is followed only when it started at or after its parent).
        [[nodiscard]] std::vector<std::pair<long long, unsigned long long>> lineage_descendants(
            const std::vector<Platform::ProcessInfo>& snapshot, const std::vector<std::pair<long long, unsigned long long>>& roots)
        {
            std::vector<ProcessTreeEntry> entries;
            std::unordered_map<long long, unsigned long long> tokens;
            entries.reserve(snapshot.size());
            for (const auto& process : snapshot)
            {
                entries.push_back({.pid = process.pid, .parent_pid = process.parent_pid, .is_console_host = false});
                tokens[process.pid] = process.start_token;
            }
            const auto token_of = [&](long long pid) -> std::optional<unsigned long long> {
                const auto it = tokens.find(pid);
                return it == tokens.end() ? std::nullopt : std::optional<unsigned long long>(it->second);
            };
            std::vector<std::pair<long long, unsigned long long>> out;
            std::unordered_set<long long> seen;
            for (const auto& [root_pid, root_token] : roots)
            {
                for (const long long pid : walk_descendants_by_lineage(entries, root_pid, root_token, token_of))
                {
                    if (seen.insert(pid).second)
                    {
                        out.emplace_back(pid, tokens[pid]);
                    }
                }
            }
            return out;
        }

        // One identity-proven, policy-checked stop. Returns true when the signal was delivered.
        bool stop_one_guarded(long long pid, unsigned long long recorded_token, std::string_view log_tag, SharedServerAncestry& ancestry)
        {
            const auto identity = victim_identity_with_seam(pid);
            if (!identity)
            {
                return false; // gone
            }
            if (identity->start_token != recorded_token)
            {
                write_process_log(std::string(log_tag) + " refused pid=" + std::to_string(pid) + " image=" + identity->image
                    + " reason=start-token-mismatch (pid reused)");
                return false;
            }
            if (const auto reason = never_stop_reason(pid, recorded_token, identity->image); !reason.empty())
            {
                write_process_log(std::string(log_tag) + " refused pid=" + std::to_string(pid) + " image=" + identity->image
                    + " reason=" + reason);
                return false;
            }
            // The compilers a shared build server runs for every session's build.
            if (const auto server = ancestry.server_of(pid, recorded_token))
            {
                write_process_log(std::string(log_tag) + " refused pid=" + std::to_string(pid) + " image=" + identity->image
                    + " reason=shared-server-descendant server=" + std::to_string(*server));
                return false;
            }
            return Platform::signal_process(pid, recorded_token, Platform::StopSignal::kill) == Platform::SignalOutcome::delivered;
        }

        [[nodiscard]] TrackedProcess tracked_from_info(const Platform::ProcessInfo& info)
        {
            TrackedProcess record;
            record.pid = info.pid;
            record.parent_pid = info.parent_pid;
            record.start_time = info.start_token;
            record.image = info.image;
            record.command_line = info.command_line;
            return record;
        }

        // A legacy command-line string as an argv, when it is a plain word list (blanks, '...' and "..."
        // quoting, backslash escapes -- exactly what Platform::native_command_line produces). Anything a
        // shell would interpret (| & ; < > ( ) $ ` * ? [ ~ #, a leading NAME=value, a newline) -> nullopt, and
        // the caller runs the line through /bin/sh -c instead.
        [[nodiscard]] std::optional<std::vector<std::string>> split_plain_command_line(std::string_view line)
        {
            std::vector<std::string> words;
            std::string word;
            bool in_word = false;
            for (std::size_t i = 0; i < line.size(); ++i)
            {
                const char c = line[i];
                if (c == ' ' || c == '\t')
                {
                    if (in_word)
                    {
                        words.push_back(std::move(word));
                        word.clear();
                        in_word = false;
                    }
                    continue;
                }
                if (std::string_view("|&;<>()$`*?[~#\n\r").find(c) != std::string_view::npos)
                {
                    return std::nullopt;
                }
                if (c == '=' && words.empty())
                {
                    return std::nullopt; // NAME=value prefix: a shell assignment
                }
                in_word = true;
                if (c == '\'')
                {
                    const auto close = line.find('\'', i + 1);
                    if (close == std::string_view::npos)
                    {
                        return std::nullopt;
                    }
                    word.append(line.substr(i + 1, close - i - 1));
                    i = close;
                }
                else if (c == '"')
                {
                    std::size_t j = i + 1;
                    for (; j < line.size() && line[j] != '"'; ++j)
                    {
                        if (line[j] == '$' || line[j] == '`')
                        {
                            return std::nullopt;
                        }
                        if (line[j] == '\\' && j + 1 < line.size() && std::string_view("\"\\$`").find(line[j + 1]) != std::string_view::npos)
                        {
                            ++j;
                        }
                        word.push_back(line[j]);
                    }
                    if (j >= line.size())
                    {
                        return std::nullopt;
                    }
                    i = j;
                }
                else if (c == '\\')
                {
                    if (i + 1 >= line.size())
                    {
                        return std::nullopt;
                    }
                    word.push_back(line[++i]);
                }
                else
                {
                    word.push_back(c);
                }
            }
            if (in_word)
            {
                words.push_back(std::move(word));
            }
            if (words.empty())
            {
                return std::nullopt;
            }
            return words;
        }

        // The child's environment: the startup snapshot, minus this process's HTTP-serving config, plus the
        // overrides (replace in place, else append), minus the removals -- the Windows arm's
        // environment_block_without_serving_config, with POSIX's case-SENSITIVE names.
        [[nodiscard]] std::vector<std::string> child_environment(
            const std::vector<std::pair<std::string, std::string>>& env_overrides, const std::vector<std::string>& env_removals)
        {
            std::vector<std::string> entries;
            for (auto& entry : Platform::inherited_environment())
            {
                const bool scrub = is_scrubbed_agent_env_entry_of(std::string_view(entry)); // kScrubbedAgentEnvPrefixes
                if (!scrub)
                {
                    entries.push_back(std::move(entry));
                }
            }
            // An override or a removal on a brand name uses its KAARNE_ spelling (Brand.hpp, CHILD ENVIRONMENTS).
            const BrandChildEnv brand_env_plan = brand_child_env(env_overrides, env_removals);

            for (const auto& [name, value] : brand_env_plan.overrides)
            {
                const std::string prefix = name + "=";
                auto existing = std::find_if(entries.begin(), entries.end(), [&](const std::string& e) { return e.starts_with(prefix); });
                if (existing != entries.end())
                {
                    *existing = prefix + value;
                }
                else
                {
                    entries.push_back(prefix + value);
                }
            }
            for (const auto& name : brand_env_plan.removals)
            {
                const std::string prefix = name + "=";
                std::erase_if(entries, [&](const std::string& e) { return e.starts_with(prefix); });
            }
            return entries;
        }
    } // namespace

    struct AgentProcess::Impl
    {
        // A test's fake (ProcessSeam.hpp); nothing below is set for it.
        std::shared_ptr<ProcessBackend> backend;
        // See the Windows arm's Impl::host.
        std::shared_ptr<AgentHostClient> host;

        long long pid = 0;
        unsigned long long start_token = 0;

        std::mutex output_mutex;
        std::string output_buffer;
        std::string error_buffer;
        bool output_mid_line = false;
        std::atomic<bool> stdout_closed{false};
        std::atomic<bool> exited{false};
        std::atomic<int> exit_code{0};
        std::string session_id_for_log = "unknown";
        bool helper_lifecycle = false; // Counted, not logged
        std::shared_ptr<SessionHarness> control_harness;

        std::mutex job_mutex;
        std::map<std::pair<long long, unsigned long long>, TrackedProcess> job_member_cache;
        std::set<std::pair<long long, unsigned long long>> job_persisted;

        // Declared LAST so it is destroyed FIRST: its reader thread calls back into the members above.
        std::unique_ptr<Platform::ChildProcess> child;
    };

    AgentProcess::AgentProcess() = default;

    AgentProcess::~AgentProcess()
    {
        if (!impl_ || impl_->backend || !impl_->child)
        {
            return;
        }
        (void)impl_->child->close_input();
        if (!impl_->exited.load())
        {
            // Same last line of defence as the Windows arm: descendants (1000 ms settle), then the direct child.
            // The Windows arm's walk still reaches a dead root's children through their stale ParentProcessId;
            // Linux reparents them at once, so the containment sweep (cgroup leaf / process group) stands in
            // for that half here.
            kill_descendant_tree(impl_->pid, std::chrono::milliseconds(1000), std::chrono::milliseconds(15000),
                /*skip_settle_if_confirmed_clean_immediately=*/false, nullptr);
            (void)impl_->child->signal_child(Platform::StopSignal::kill);
            (void)terminate_job_members();
        }
        impl_->child.reset(); // joins the reader (poll-driven, bounded), reaps the direct child
    }

    namespace
    {
        [[nodiscard]] std::expected<std::unique_ptr<AgentProcess>, Error> spawn_error(std::string message)
        {
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::spawn: " + std::move(message)});
        }
    } // namespace

    // The one POSIX spawn: `argv` is the real argv (from a CommandSpec, or split from a legacy line);
    // `command_line` is what a test spawn hook sees, exactly as on Windows.
    std::expected<std::unique_ptr<AgentProcess>, Error> AgentProcess::spawn_argv(const std::vector<std::string>& argv,
        const std::string& command_line, const std::filesystem::path& working_dir,
        const std::vector<std::pair<std::string, std::string>>& env_overrides, const std::string& session_id_for_log,
        bool supports_control_request_interrupt, const std::vector<std::string>& env_removals, bool separate_stderr,
        std::shared_ptr<SessionHarness> control_harness, Platform::ProcessPriority priority, const Platform::ProcessMemoryLimit& memory_limit)
    {
        // The FakeProcess seam answers first on POSIX too.
        // `priority` reaches the hook only; the POSIX spawn below does not apply it yet.
        // So does `memory_limit` -- POSIX applies no commit limit (memory_usage() reports
        // unsupported); the equivalents would be RLIMIT_DATA per process and a cgroup-v2 memory.max scope.
        if (auto hooked = detail::try_spawn_via_hook(SpawnRequest{command_line, working_dir, env_overrides, session_id_for_log,
                supports_control_request_interrupt, env_removals, separate_stderr, control_harness, priority, memory_limit}))
        {
            if (!*hooked)
            {
                return std::unexpected(hooked->error());
            }
            if (**hooked == nullptr)
            {
                return spawn_error("test spawn hook returned a null backend");
            }
            auto fake = std::unique_ptr<AgentProcess>(new AgentProcess());
            fake->impl_ = std::make_unique<Impl>();
            fake->impl_->backend = std::move(**hooked);
            return fake;
        }

        // The host backend (see the Windows arm). The argv goes to the host as
        // a direct CommandSpec, which posix_argv renders back to exactly this argv.
        if (AgentHostLaunchScope::current() != nullptr && !argv.empty())
        {
            Platform::CommandSpec host_command;
            host_command.program = Platform::CommandArg(argv.front());
            for (std::size_t i = 1; i < argv.size(); ++i)
            {
                host_command.args.emplace_back(argv[i]);
            }
            host_command.cwd = working_dir;
            host_command.env_overrides = env_overrides;
            host_command.env_removals = env_removals;
            host_command.separate_stderr = separate_stderr;
            if (auto hosted = try_spawn_via_agent_host(std::move(host_command), session_id_for_log, supports_control_request_interrupt, control_harness))
            {
                if (!*hosted)
                {
                    return std::unexpected(hosted->error());
                }
                auto agent = std::unique_ptr<AgentProcess>(new AgentProcess());
                agent->impl_ = std::make_unique<Impl>();
                agent->impl_->host = **hosted;
                agent->impl_->backend = std::move(**hosted);
                return agent;
            }
        }

        auto agent = std::unique_ptr<AgentProcess>(new AgentProcess());
        agent->impl_ = std::make_unique<Impl>();
        Impl* impl = agent->impl_.get();
        impl->session_id_for_log = session_id_for_log.empty() ? "unknown" : session_id_for_log;
        impl->helper_lifecycle = !argv.empty() && is_short_lived_helper("\"" + argv.front() + "\"");
        impl->control_harness = control_harness
            ? std::move(control_harness)
            : (supports_control_request_interrupt ? make_claude_session_harness() : nullptr);

        Platform::ChildSpawnOptions options;
        options.argv = argv;
        options.cwd = working_dir;
        options.environment = child_environment(env_overrides, env_removals);
        options.separate_stderr = separate_stderr;
        // Same order as the Windows reader: bytes land in output_buffer FIRST, then the adapter observes the
        // raw chunk (a leaf call, no Impl lock held).
        const auto persist_stdout = [impl](std::string_view chunk, bool final) {
            std::string filtered = impl->control_harness ? impl->control_harness->filter_persisted_output(chunk, final) : std::string(chunk);
            if (filtered.empty())
            {
                return;
            }
            std::lock_guard<std::mutex> lock(impl->output_mutex);
            impl->output_buffer.append(filtered);
        };
        options.on_stdout = [impl, persist_stdout](std::string_view chunk) {
            persist_stdout(chunk, false);
            if (impl->control_harness)
            {
                impl->control_harness->observe_control_output(chunk);
            }
        };
        options.on_stderr = [impl](std::string_view chunk) {
            std::lock_guard<std::mutex> lock(impl->output_mutex);
            impl->error_buffer.append(chunk);
        };
        options.on_stdout_closed = [impl, persist_stdout] {
            persist_stdout({}, true);
            impl->stdout_closed.store(true);
        };
        options.on_finished = [impl, persist_stdout](const Platform::ChildExit& exit) {
            persist_stdout({}, true); // idempotent
            if (impl->helper_lifecycle)
            {
                AsyncLog::count_helper_lifecycle(AsyncLog::HelperEvent::pipe_closed, impl->session_id_for_log);
            }
            else
            {
                write_process_log("agent-process pipe-closed pid=" + std::to_string(impl->pid) + " session=" + impl->session_id_for_log);
            }
            impl->stdout_closed.store(true);
            impl->exit_code.store(exit.code);
            impl->exited.store(true);
            if (impl->helper_lifecycle)
            {
                AsyncLog::count_helper_lifecycle(AsyncLog::HelperEvent::exited, impl->session_id_for_log);
            }
            if (!impl->helper_lifecycle || exit.code < 0) // a signal death keeps its line
            {
                write_process_log("agent-process exited pid=" + std::to_string(impl->pid) + " session=" + impl->session_id_for_log
                    + " exitCode=" + std::to_string(exit.code));
            }
        };

        auto child = Platform::ChildProcess::spawn(std::move(options));
        if (!child)
        {
            return spawn_error(child.error());
        }
        impl->pid = (*child)->pid();
        impl->start_token = (*child)->start_token();
        impl->child = std::move(*child);
        if (impl->helper_lifecycle)
        {
            AsyncLog::count_helper_lifecycle(AsyncLog::HelperEvent::spawn, impl->session_id_for_log);
        }
        else
        {
            write_process_log("agent-process spawn pid=" + std::to_string(impl->pid) + " session=" + impl->session_id_for_log
                + " containment=" + (impl->child->containment() == Platform::Containment::cgroup ? "cgroup" : "process-group"));
        }
        return agent;
    }

    std::expected<std::unique_ptr<AgentProcess>, Error> AgentProcess::spawn(const std::string& command_line,
        const std::filesystem::path& working_dir, const std::vector<std::pair<std::string, std::string>>& env_overrides,
        const std::string& session_id_for_log, bool supports_control_request_interrupt, const std::vector<std::string>& env_removals,
        bool separate_stderr, std::shared_ptr<SessionHarness> control_harness, Platform::ProcessPriority priority,
        const Platform::ProcessMemoryLimit& memory_limit)
    {
        // The legacy string entry: a plain word list runs directly; anything shell-shaped runs via /bin/sh -c.
        std::vector<std::string> argv;
        if (auto words = split_plain_command_line(command_line))
        {
            argv = std::move(*words);
        }
        else
        {
            argv = {"/bin/sh", "-c", command_line};
        }
        return spawn_argv(argv, command_line, working_dir, env_overrides, session_id_for_log, supports_control_request_interrupt,
            env_removals, separate_stderr, std::move(control_harness), priority, memory_limit);
    }

    // On POSIX the argv goes to execve as is (posix_argv); the hook
    // still sees the same native_command_line string as before.
    std::expected<std::unique_ptr<AgentProcess>, Error> AgentProcess::spawn(const Platform::CommandSpec& command,
        const std::string& session_id_for_log, bool supports_control_request_interrupt, std::shared_ptr<SessionHarness> control_harness)
    {
        return spawn_argv(Platform::posix_argv(command), Platform::native_command_line(command), command.cwd, command.env_overrides,
            session_id_for_log, supports_control_request_interrupt, command.env_removals, command.separate_stderr,
            std::move(control_harness), command.priority, command.memory_limit);
    }

    std::string AgentProcess::read_output(std::optional<std::size_t> max_bytes)
    {
        if (impl_->backend)
        {
            return impl_->backend->read_output(max_bytes);
        }
        std::string out;
        {
            std::lock_guard<std::mutex> lock(impl_->output_mutex);
            if (!max_bytes.has_value() || impl_->output_buffer.size() <= *max_bytes)
            {
                out = std::move(impl_->output_buffer);
                impl_->output_buffer.clear();
            }
            else
            {
                const std::size_t cut = utf8_safe_cut_point(impl_->output_buffer, *max_bytes);
                if (cut == 0)
                {
                    return {};
                }
                out = impl_->output_buffer.substr(0, cut);
                impl_->output_buffer.erase(0, cut);
                if (!out.empty())
                {
                    impl_->output_mid_line = out.back() != '\n';
                }
                return out;
            }
            if (!out.empty())
            {
                impl_->output_mid_line = out.back() != '\n';
            }
            if (!impl_->control_harness || impl_->output_mid_line)
            {
                return out;
            }
        }
        out += impl_->control_harness->take_transcript_output();
        return out;
    }

    std::string AgentProcess::read_error()
    {
        if (impl_->backend)
        {
            return impl_->backend->read_error();
        }
        std::lock_guard<std::mutex> lock(impl_->output_mutex);
        std::string out = std::move(impl_->error_buffer);
        impl_->error_buffer.clear();
        return out;
    }

    bool AgentProcess::output_closed() const
    {
        if (impl_->backend)
        {
            return impl_->backend->output_closed();
        }
        return impl_->stdout_closed.load();
    }

    std::expected<void, Error> AgentProcess::write_input(const std::string& text, std::optional<std::chrono::steady_clock::time_point> deadline)
    {
        if (impl_->backend)
        {
            return impl_->backend->write_input(text, deadline);
        }
        if (impl_->exited.load())
        {
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: process has already exited"});
        }
        if (auto written = impl_->child->write_input(text, deadline); !written)
        {
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: " + written.error()});
        }
        return {};
    }

    std::expected<void, Error> AgentProcess::close_input()
    {
        if (impl_->backend)
        {
            return impl_->backend->close_input();
        }
        if (!impl_->child->close_input())
        {
            return std::unexpected(Error{.code = 0,
                .message = "AgentProcess::close_input: a blocked stdin write did not settle within 2 s of cancellation "
                           "(stdin refuses new writes)"});
        }
        return {};
    }

    ProcessStatus AgentProcess::status()
    {
        if (impl_->backend)
        {
            return impl_->backend->status();
        }
        return impl_->exited.load() ? ProcessStatus::Exited : ProcessStatus::Running;
    }

    std::optional<long long> AgentProcess::pid() const
    {
        if (impl_->host)
        {
            return impl_->host->child_pid(); // See the Windows arm
        }
        if (impl_->backend)
        {
            return std::nullopt; // A fake never names a real pid
        }
        return impl_->pid;
    }

    // The containment tracker (cgroup leaf or process group) always exists on POSIX.
    bool AgentProcess::has_job_tracker() const { return impl_->host != nullptr || (!impl_->backend && impl_->child != nullptr); }

    // POSIX measures nothing and applies no limit (the header's JobMemoryUsage: supported false);
    // a fake answers for itself.
    JobMemoryUsage AgentProcess::memory_usage()
    {
        if (impl_->backend)
        {
            return impl_->backend->memory_usage();
        }
        return {};
    }

    bool AgentProcess::has_root_exited() const
    {
        if (impl_->backend)
        {
            return impl_->backend->has_root_exited();
        }
        return impl_->child->exit_status().has_value();
    }

    std::vector<TrackedProcess> AgentProcess::job_members()
    {
        if (impl_->host)
        {
            // The host's last PROCS_REPLY (polled by the client's reader thread; memory only).
            return tracked_from_host_procs(impl_->host->cached_procs());
        }
        std::lock_guard<std::mutex> lock(impl_->job_mutex);
        std::vector<TrackedProcess> members;
        if (impl_->backend || !impl_->child)
        {
            return members;
        }
        // Contained members (identity from the observation that proved membership) plus, while the root
        // lives, its lineage descendants (a pgid fallback child that moved to a new group).
        std::vector<Platform::ProcessInfo> found = impl_->child->contained_processes();
        if (!impl_->child->exit_status())
        {
            for (const auto& [pid, token] : lineage_descendants(Platform::snapshot_processes(false), {{impl_->pid, impl_->start_token}}))
            {
                if (std::none_of(found.begin(), found.end(), [&](const Platform::ProcessInfo& p) { return p.pid == pid; }))
                {
                    found.push_back(Platform::ProcessInfo{.pid = pid, .start_token = token});
                }
            }
        }
        std::set<std::pair<long long, unsigned long long>> live_keys;
        for (const auto& info : found)
        {
            const auto key = std::make_pair(info.pid, info.start_token);
            auto cached = impl_->job_member_cache.find(key);
            if (cached == impl_->job_member_cache.end())
            {
                auto detailed = Platform::query_process(info.pid, /*want_command_line=*/true);
                if (!detailed || detailed->start_token != info.start_token)
                {
                    continue; // exited (or reused) since it was listed
                }
                cached = impl_->job_member_cache.emplace(key, tracked_from_info(*detailed)).first;
            }
            live_keys.insert(key);
            members.push_back(cached->second);
        }
        std::erase_if(impl_->job_member_cache, [&](const auto& entry) { return !live_keys.contains(entry.first); });
        std::erase_if(impl_->job_persisted, [&](const auto& key) { return !live_keys.contains(key); });
        return members;
    }

    std::vector<TrackedProcess> AgentProcess::unpersisted_job_members()
    {
        auto members = job_members();
        std::lock_guard<std::mutex> lock(impl_->job_mutex);
        std::erase_if(members, [&](const TrackedProcess& record) {
            return impl_->job_persisted.contains(std::make_pair(record.pid, record.start_time));
        });
        return members;
    }

    void AgentProcess::mark_job_members_persisted(const std::vector<TrackedProcess>& records)
    {
        std::lock_guard<std::mutex> lock(impl_->job_mutex);
        for (const auto& record : records)
        {
            impl_->job_persisted.insert(std::make_pair(record.pid, record.start_time));
        }
    }

    TerminateTrackedResult AgentProcess::terminate_job_members()
    {
        TerminateTrackedResult result;
        if (impl_->backend || !impl_->child)
        {
            return result;
        }
        std::lock_guard<std::mutex> lock(impl_->job_mutex);
        // A member may fork while its siblings die: re-list until a pass stops nothing new, bounded like
        // the Windows arm's kMaxJobPasses.
        constexpr int kMaxJobPasses = 3;
        std::set<std::pair<long long, unsigned long long>> handled;
        for (int pass = 0; pass < kMaxJobPasses; ++pass)
        {
            int killed_this_pass = 0;
            const auto members = impl_->child->contained_processes();
            SharedServerAncestry ancestry; // One table per pass, taken (lazily) after the member list
            for (const auto& member : members)
            {
                const auto key = std::make_pair(member.pid, member.start_token);
                if (handled.contains(key))
                {
                    continue;
                }
                handled.insert(key);
                if (const auto reason = never_stop_reason(member.pid, member.start_token, member.image); !reason.empty())
                {
                    ++result.refused;
                    write_process_log("tracked-kill refused pid=" + std::to_string(member.pid) + " image=" + member.image
                        + " reason=" + reason + " session=" + impl_->session_id_for_log);
                    continue;
                }
                // See the Windows arm.
                if (const auto server = ancestry.server_of(member.pid, member.start_token))
                {
                    ++result.refused;
                    write_process_log("tracked-kill refused pid=" + std::to_string(member.pid) + " image=" + member.image
                        + " reason=shared-server-descendant server=" + std::to_string(*server) + " session=" + impl_->session_id_for_log);
                    continue;
                }
                // The command line, read before the kill (the ended-process ledger).
                std::string command_line = member.command_line;
                if (command_line.empty())
                {
                    if (const auto info = Platform::query_process(member.pid, /*want_command_line=*/true); info && info->start_token == member.start_token)
                    {
                        command_line = info->command_line;
                    }
                }
                switch (Platform::signal_process(member.pid, member.start_token, Platform::StopSignal::kill))
                {
                case Platform::SignalOutcome::delivered:
                    ++result.killed;
                    ++killed_this_pass;
                    result.killed_pids.push_back(member.pid);
                    write_process_log("tracked-kill job-member pid=" + std::to_string(member.pid) + " image=" + member.image
                        + " session=" + impl_->session_id_for_log);
                    note_ended_process(member.pid, member.image, command_line, impl_->session_id_for_log);
                    break;
                case Platform::SignalOutcome::gone:
                    ++result.gone;
                    break;
                case Platform::SignalOutcome::mismatch:
                    ++result.mismatch;
                    break;
                default:
                    ++result.refused;
                    break;
                }
            }
            if (killed_this_pass == 0)
            {
                break;
            }
        }
        return result;
    }

    void AgentProcess::kill()
    {
        if (impl_->backend)
        {
            impl_->backend->kill();
            return;
        }
        if (impl_->exited.load())
        {
            return;
        }
        // Same order and budgets as the Windows arm: lineage descendants first (identity-guarded, 1000 ms
        // settle, skipped when the first snapshot is already clean), then the direct child (pinned: not
        // reaped, so its pid cannot name anything else), then every contained member (cgroup leaf / process
        // group) -- the orphans a ppid walk can no longer reach once their parent died and they were
        // reparented. The reader thread sets `exited` itself once the pipes close.
        constexpr auto kKillDescendantSettleBudget = std::chrono::milliseconds(1000);
        kill_descendant_tree(impl_->pid, kKillDescendantSettleBudget, std::chrono::milliseconds(15000),
            /*skip_settle_if_confirmed_clean_immediately=*/true, nullptr);
        (void)impl_->child->signal_child(Platform::StopSignal::kill);
        (void)terminate_job_members();
    }

    std::expected<InterruptOutcome, Error> AgentProcess::interrupt(InterruptFallback fallback)
    {
        if (impl_->backend)
        {
            return impl_->backend->interrupt(fallback);
        }
        if (impl_->exited.load())
        {
            return InterruptOutcome{.mechanism = InterruptMechanism::AlreadyExited};
        }
        if (impl_->control_harness)
        {
            auto request = impl_->control_harness->begin_interrupt();
            if (!request)
            {
                write_process_log("agent-process interrupt-control-request pid=" + std::to_string(impl_->pid)
                    + " session=" + impl_->session_id_for_log + " outcome=adapter_refused");
                return std::unexpected(request.error());
            }
            const auto sent = write_input(request->wire);
            const InterruptAcknowledgement acknowledgement = sent
                ? await_interrupt_acknowledgement(*request, std::chrono::milliseconds(kControlResponseWaitMs))
                : InterruptAcknowledgement::Unknown;
            impl_->control_harness->abandon_interrupt(request->id);
            if (sent)
            {
                if (auto mapped = interrupt_outcome_for(acknowledgement))
                {
                    write_process_log("agent-process interrupt-control-request pid=" + std::to_string(impl_->pid)
                        + " session=" + impl_->session_id_for_log + " outcome=" + (mapped->has_value() ? "success" : "error_response"));
                    return std::move(*mapped);
                }
                write_process_log("agent-process interrupt-control-request pid=" + std::to_string(impl_->pid)
                    + " session=" + impl_->session_id_for_log + " outcome=timeout_fallback_to_console_helper");
            }
            else
            {
                write_process_log("agent-process interrupt-control-request pid=" + std::to_string(impl_->pid)
                    + " session=" + impl_->session_id_for_log + " outcome=write_failed_fallback_to_console_helper");
            }
            if (fallback == InterruptFallback::None)
            {
                return std::unexpected(Error{.code = 0,
                    .message = "AgentProcess::interrupt: the harness did not acknowledge the control_request within "
                        + std::to_string(kControlResponseWaitMs) + "ms (console-helper fallback disabled for this caller)"});
            }
        }
        else if (fallback == InterruptFallback::None)
        {
            return std::unexpected(Error{.code = 0,
                .message = "AgentProcess::interrupt: this harness was not spawned with stream-json control_request support "
                           "(console-helper fallback disabled for this caller)"});
        }
        // POSIX: the console-helper fallback is a plain SIGINT to the direct child (no helper process).
        if (!impl_->child->signal_child(Platform::StopSignal::interrupt))
        {
            if (impl_->child->exit_status())
            {
                return InterruptOutcome{.mechanism = InterruptMechanism::AlreadyExited};
            }
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::interrupt: SIGINT could not be delivered"});
        }
        return InterruptOutcome{.mechanism = InterruptMechanism::ConsoleHelper};
    }

    std::optional<int> AgentProcess::wait(std::optional<int> timeout_ms, std::source_location caller)
    {
        if (impl_->backend)
        {
            return impl_->backend->wait(timeout_ms);
        }
        std::optional<Storage::ScopedSlowIoSpan> slow_io_span;
        if (!timeout_ms || *timeout_ms > 0)
        {
            slow_io_span.emplace("AgentProcess::wait pid=" + std::to_string(impl_->pid) + " session=" + impl_->session_id_for_log
                    + " timeoutMs=" + (timeout_ms ? std::to_string(*timeout_ms) : std::string("infinite")),
                timeout_ms ? std::chrono::milliseconds(*timeout_ms) + std::chrono::milliseconds(5000) : std::chrono::milliseconds(0),
                Storage::CallSiteLabel(Storage::format_source_location(caller)));
        }
        const auto status = impl_->child->wait_exit(
            timeout_ms ? std::optional<std::chrono::milliseconds>(std::chrono::milliseconds(*timeout_ms)) : std::nullopt);
        if (!status)
        {
            return std::nullopt;
        }
        // Same bounded reader wait as the Windows arm (5 s), so exit_code/exited are final when it can be.
        if (!impl_->child->wait_reader_finished(std::chrono::milliseconds(5000)))
        {
            write_process_log("agent-process wait: reader did not finish within 5000ms of the process exiting pid="
                + std::to_string(impl_->pid) + " session=" + impl_->session_id_for_log);
        }
        return status->code;
    }

    // ---------------------------------------------------------------------------------------------------
    // Free functions (ProcessSupervisor.hpp) on Platform::ProcessTable.

    std::optional<TrackedProcess> query_tracked_process(long long pid)
    {
        auto info = Platform::query_process(pid, /*want_command_line=*/true);
        if (!info)
        {
            return std::nullopt;
        }
        return tracked_from_info(*info);
    }

    bool is_tracked_process_alive(const TrackedProcess& record)
    {
        return Platform::is_same_process_alive(record.pid, record.start_time);
    }

    TerminateTrackedResult terminate_recorded_processes(const std::vector<TrackedProcess>& records)
    {
        TerminateTrackedResult result;
        SharedServerAncestry ancestry; // One table for the whole list, taken on first use
        for (const auto& record : records)
        {
            if (record.pid <= 0 || record.start_time == 0)
            {
                ++result.mismatch; // no identity to prove against -- never a kill candidate.
                continue;
            }
            const auto live = Platform::query_process(record.pid, false);
            if (!live)
            {
                ++result.gone;
                continue;
            }
            if (live->start_token != record.start_time)
            {
                // THE pid-reuse guard: same number, different process.
                ++result.mismatch;
                write_process_log("tracked-kill refused pid=" + std::to_string(record.pid) + " reason=start-time-mismatch (pid reused)");
                continue;
            }
            if (const auto reason = never_stop_reason(record.pid, record.start_time, live->image); !reason.empty())
            {
                ++result.refused;
                write_process_log("tracked-kill refused pid=" + std::to_string(record.pid) + " image=" + live->image
                    + " reason=never-kill-image (" + reason + ")");
                continue;
            }
            // See the Windows arm.
            if (const auto server = ancestry.server_of(record.pid, record.start_time))
            {
                ++result.refused;
                write_process_log("tracked-kill refused pid=" + std::to_string(record.pid) + " image=" + live->image
                    + " reason=shared-server-descendant server=" + std::to_string(*server));
                continue;
            }
            switch (Platform::signal_process(record.pid, record.start_time, Platform::StopSignal::kill))
            {
            case Platform::SignalOutcome::delivered:
                ++result.killed;
                result.killed_pids.push_back(record.pid);
                write_process_log("tracked-kill recorded pid=" + std::to_string(record.pid) + " image=" + live->image);
                note_ended_process(record.pid, live->image, record.command_line, {});
                break;
            case Platform::SignalOutcome::gone:
                ++result.gone;
                break;
            case Platform::SignalOutcome::mismatch:
                ++result.mismatch;
                write_process_log("tracked-kill refused pid=" + std::to_string(record.pid) + " reason=start-time-mismatch (pid reused)");
                break;
            case Platform::SignalOutcome::denied:
                ++result.refused;
                write_process_log("tracked-kill refused pid=" + std::to_string(record.pid) + " reason=access-denied");
                break;
            case Platform::SignalOutcome::failed:
                ++result.refused;
                break;
            }
        }
        return result;
    }

    std::vector<TrackedProcess> enumerate_machine_processes()
    {
        std::vector<TrackedProcess> out;
        for (const auto& info : Platform::snapshot_processes(/*details=*/true))
        {
            out.push_back(tracked_from_info(info));
        }
        return out;
    }

    std::string format_process_start_time(unsigned long long start_time)
    {
        return Platform::format_start_token(start_time);
    }

    void set_slow_descendant_enumeration_for_test(std::chrono::milliseconds delay)
    {
        g_slow_descendant_enumeration_ms_for_test.store(delay.count());
    }

    void set_inject_fake_leftover_pid_for_test(long long pid)
    {
        g_inject_fake_leftover_pid_for_test.store(pid);
    }

    void set_inject_fake_root_reuse_for_test(long long pid, unsigned long long fake_creation_time, int real_calls_before_reuse)
    {
        g_fake_reuse_creation_time_for_test.store(static_cast<long long>(fake_creation_time));
        g_fake_reuse_real_calls_remaining_for_test.store(real_calls_before_reuse);
        g_fake_reuse_pid_for_test.store(pid);
    }

    void set_inject_fake_victim_reuse_for_test(long long pid, unsigned long long fake_creation_time, int real_calls_before_reuse)
    {
        g_fake_victim_reuse_creation_time_for_test.store(static_cast<long long>(fake_creation_time));
        g_fake_victim_reuse_real_calls_remaining_for_test.store(real_calls_before_reuse);
        g_fake_victim_reuse_pid_for_test.store(pid);
    }

    bool is_hard_blocked_kill_image(const std::wstring& image_path)
    {
        // Image names in the policy are ASCII; anything else cannot match, so a lossy narrowing is exact here.
        std::string narrow;
        narrow.reserve(image_path.size());
        for (const wchar_t c : image_path)
        {
            narrow.push_back(c >= 0 && c < 0x80 ? static_cast<char>(c) : '?');
        }
        return StopPolicy::is_hard_blocked_image(narrow);
    }

    // Linux reparents an orphan to init (or a subreaper) the moment its parent dies, so -- unlike Windows'
    // stale ParentProcessId -- a dead root has no descendants left to walk. The rules, per pass:
    //   root Alive (its token still matches the one taken at entry): walk the lineage from it, recording every
    //     descendant (pid, token) as TRUSTED;
    //   root gone or Reused: never walk from the root again; only trusted descendants whose token still matches,
    //     plus THEIR lineage (a child started after its parent), are candidates.
    // Every victim: a fresh identity re-check (victim seam honoured), StopPolicy refusals, then
    // Platform::signal_process -- the token proven on the pidfd it signals. `root_process_handle` is unused on
    // POSIX (the token is the anchor). Passes, settle window, deadline and leftover reporting are the
    // Windows arm's, unchanged.
    KillDescendantTreeResult kill_descendant_tree(
        long long root_pid, std::chrono::milliseconds settle_budget, std::chrono::milliseconds deadline,
        bool skip_settle_if_confirmed_clean_immediately, void* /*root_process_handle*/)
    {
        KillDescendantTreeResult result;
        const std::optional<unsigned long long> original_root_token = root_token_with_seam(root_pid);
        std::unordered_map<long long, unsigned long long> trusted;

        const auto gather = [&]() -> std::vector<std::pair<long long, unsigned long long>> {
            if (const auto delay_ms = g_slow_descendant_enumeration_ms_for_test.load(); delay_ms > 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            }
            const auto snapshot = Platform::snapshot_processes(false);
            std::unordered_map<long long, unsigned long long> live;
            for (const auto& process : snapshot)
            {
                live[process.pid] = process.start_token;
            }
            std::vector<std::pair<long long, unsigned long long>> roots;
            const auto current_root_token = root_token_with_seam(root_pid);
            if (original_root_token && current_root_token && *current_root_token == *original_root_token)
            {
                roots.emplace_back(root_pid, *original_root_token);
            }
            std::erase_if(trusted, [&](const auto& entry) {
                const auto it = live.find(entry.first);
                return it == live.end() || it->second != entry.second;
            });
            for (const auto& entry : trusted)
            {
                roots.push_back(entry);
            }
            std::vector<std::pair<long long, unsigned long long>> candidates;
            for (const auto& entry : trusted)
            {
                candidates.push_back(entry);
            }
            for (const auto& descendant : lineage_descendants(snapshot, roots))
            {
                if (descendant.first == root_pid)
                {
                    continue;
                }
                if (trusted.emplace(descendant.first, descendant.second).second)
                {
                    candidates.push_back(descendant);
                }
            }
            if (const auto fake_pid = g_inject_fake_leftover_pid_for_test.load(); fake_pid != 0)
            {
                candidates.emplace_back(fake_pid, 0);
            }
            return candidates;
        };
        const auto kill_candidates = [&](const std::vector<std::pair<long long, unsigned long long>>& candidates) {
            int killed = 0;
            SharedServerAncestry ancestry; // One table per pass, after the candidates were gathered
            for (const auto& [pid, token] : candidates)
            {
                if (token != 0 && stop_one_guarded(pid, token, "kill-tree", ancestry))
                {
                    ++killed;
                }
            }
            return killed;
        };

        const auto overall_deadline = std::chrono::steady_clock::now() + deadline;
        bool deadline_exceeded = false;
        bool confirmed_clean = false;
        bool any_descendant_observed = false;
        constexpr int kMaxDescendantPasses = 3;
        for (int pass = 0; pass < kMaxDescendantPasses; ++pass)
        {
            if (std::chrono::steady_clock::now() >= overall_deadline)
            {
                deadline_exceeded = true;
                break;
            }
            ++result.passes;
            const auto candidates = gather();
            if (candidates.empty())
            {
                confirmed_clean = true;
                break;
            }
            any_descendant_observed = true;
            result.killed += kill_candidates(candidates);
            // A killed descendant is gone from the next snapshot; one that survived (refused, or still
            // exiting) keeps the loop honest via the pass bound.
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        const bool settle_gate = !skip_settle_if_confirmed_clean_immediately || any_descendant_observed;
        if (!deadline_exceeded && settle_budget.count() > 0 && settle_gate)
        {
            constexpr auto kSettlePollInterval = std::chrono::milliseconds(100);
            constexpr int kRequiredConsecutiveEmptyPolls = 3;
            const auto settle_deadline = (std::min)(std::chrono::steady_clock::now() + settle_budget, overall_deadline);
            int consecutive_empty_polls = 0;
            while (std::chrono::steady_clock::now() < settle_deadline && consecutive_empty_polls < kRequiredConsecutiveEmptyPolls)
            {
                std::this_thread::sleep_for(kSettlePollInterval);
                if (std::chrono::steady_clock::now() >= overall_deadline)
                {
                    deadline_exceeded = true;
                    break;
                }
                ++result.passes;
                const auto candidates = gather();
                if (candidates.empty())
                {
                    ++consecutive_empty_polls;
                    continue;
                }
                consecutive_empty_polls = 0;
                result.killed += kill_candidates(candidates);
            }
            if (consecutive_empty_polls >= kRequiredConsecutiveEmptyPolls)
            {
                confirmed_clean = true;
            }
        }

        if (!confirmed_clean)
        {
            for (const auto& candidate : gather())
            {
                result.leftover_pids.push_back(candidate.first);
            }
            write_process_log("kill-tree " + std::string(deadline_exceeded ? "deadline" : "unconfirmed") + " passes="
                + std::to_string(result.passes) + " killed=" + std::to_string(result.killed)
                + " leftover=" + std::to_string(result.leftover_pids.size()));
        }
        return result;
    }
    // POSIX has no desktops; a child keeps the caller's session as before.
    std::string agent_desktop_for_spawn() { return {}; }
#endif
    bool is_scrubbed_agent_env_entry(std::string_view entry)
    {
        return is_scrubbed_agent_env_entry_of(entry);
    }

    std::string interrupt_helper_file_text(const std::filesystem::path& /*dir*/)
    {
        return std::string(Brand::kInterruptHelperBinaryName) + ".exe";
    }

    std::string interrupt_helper_startup_line(const std::filesystem::path& dir)
    {
        const std::string self_name = std::string(Brand::kBinaryName) + ".exe";
        const std::string helper = interrupt_helper_file_text(dir);
        return resolve_program_file(dir, kInterruptHelperProgram, ".exe").exists()
            ? "interrupt-helper present: " + helper + " found next to " + self_name
            : "interrupt-helper MISSING: " + helper + " not found next to " + self_name + " -- "
              "AgentProcess::interrupt() will fail for every session until it's deployed alongside " + self_name;
    }
} // namespace kaarne::Orchestrator
