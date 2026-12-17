// SPDX-License-Identifier: AGPL-3.0-or-later
// See
// DaemonControl.hpp for what this module is and why it exists.

// httplib.h first: it pulls in winsock2.h, which must precede Windows.h.
#include <httplib.h>

#include "kaarne/DaemonControl.hpp"
#include "kaarne/Brand.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Mcp/DaemonJobTrace.hpp" // The witness holds its parent's pid number
#include "kaarne/Mcp/RoleProviderResolver.hpp" // default_workspace_id
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Platform/DetachedLaunch.hpp" // start_process_outside_job (the WMI relay)
#include "kaarne/Platform/Environment.hpp"   // The startup environment snapshot
#include "kaarne/Platform/LogFile.hpp" // Atomic appends to daemon-control.log
#include "kaarne/Platform/NamedText.hpp" // The daemon publishes its KAARNE_HOME per port
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/PlatformName.hpp" // stop_channel_name
#include "kaarne/Platform/Process.hpp"
#include "kaarne/Platform/ProcessEnv.hpp"
#include "kaarne/Platform/ProcessTable.hpp" // daemon record identity, own parent
#include "kaarne/ProjectRoot.hpp" // The data root the relay must keep
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/OrgChartStore.hpp" // tell_user_once
#include "kaarne/Storage/SqliteDriver.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>

#include <algorithm>
#include <cwctype>
#include <map>
#include <mutex>
#include <set>
#include <tuple>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
// listening_pids (GetExtendedTcpTable). Same
// #pragma comment(lib, ...) idiom Storage/Dump.cpp uses.
#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")
#endif

namespace kaarne::DaemonControl
{
    namespace
    {
        // The command a person is told to type, and the prefix of what `--detach`,
        // `--stop` and `--restart` print, is Brand::brand_command, never the legacy spelling.
        // the log headers and StopLog labels are built with it too -- no program parses them.
        using Brand::brand_command;

        [[nodiscard]] std::optional<int> parse_port_text(const std::string& text)
        {
            int port = 0;
            const auto result = std::from_chars(text.data(), text.data() + text.size(), port);
            if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || port <= 0 || port > 65535)
            {
                return std::nullopt;
            }
            return port;
        }

        [[nodiscard]] std::string utc_stamp(const char* format)
        {
            const std::time_t now = std::time(nullptr);
            char stamp[32] = "unknown-time";
            std::tm utc{};
            if (Platform::utc_tm(now, utc))
            {
                std::strftime(stamp, sizeof(stamp), format, &utc);
            }
            return stamp;
        }

        [[nodiscard]] std::uintmax_t file_size_or_zero(const std::filesystem::path& path)
        {
            std::error_code ec;
            const auto size = std::filesystem::file_size(path, ec);
            return ec ? 0 : size;
        }

        // The lines of `path` from byte `offset` on (a file that shrank --
        // rotated/truncated -- is read from the start), keeping only the
        // last `max_lines`, or only those containing one of `needles` when
        // that list is non-empty.
        [[nodiscard]] std::vector<std::string> lines_since(
            const std::filesystem::path& path, std::uintmax_t offset, std::size_t max_lines, const std::vector<std::string>& needles = {})
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return {};
            }
            if (offset > 0 && file_size_or_zero(path) >= offset)
            {
                in.seekg(static_cast<std::streamoff>(offset));
            }
            std::deque<std::string> kept;
            std::string line;
            while (std::getline(in, line))
            {
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                bool wanted = needles.empty();
                for (const auto& needle : needles)
                {
                    wanted = wanted || line.find(needle) != std::string::npos;
                }
                if (!wanted)
                {
                    continue;
                }
                kept.push_back(line);
                if (kept.size() > max_lines)
                {
                    kept.pop_front();
                }
            }
            return {kept.begin(), kept.end()};
        }

        void print_tail(std::ostream& out, const char* label, const std::filesystem::path& path, std::uintmax_t offset)
        {
            const auto lines = lines_since(path, offset, 30);
            out << "---- " << label << " (" << utf8_string(path) << ")"
                << (lines.empty() ? ": nothing written since launch" : ", since launch:") << "\n";
            for (const auto& line : lines)
            {
                out << "  " << line << "\n";
            }
        }

        [[nodiscard]] std::string pid_list(const std::vector<std::uint32_t>& pids)
        {
            std::string out;
            for (const auto pid : pids)
            {
                out += (out.empty() ? "" : ",") + std::to_string(pid);
            }
            return out;
        }

        [[nodiscard]] std::vector<std::string> rest_of(const std::vector<std::string>& args)
        {
            return args.size() > 1 ? std::vector<std::string>(args.begin() + 1, args.end()) : std::vector<std::string>{};
        }

        // same_home's normal form (moved out of it unchanged for home_key):
        // canonical, preferred separators, no trailing one.
        [[nodiscard]] std::string normal_home_text(const std::filesystem::path& p)
        {
            std::error_code ec;
            auto canonical = std::filesystem::weakly_canonical(p, ec);
            if (ec)
            {
                canonical = p.lexically_normal();
            }
            canonical.make_preferred();
            std::string text = utf8_string(canonical);
            while (text.size() > 1 && (text.back() == '\\' || text.back() == '/'))
            {
                text.pop_back();
            }
            return text;
        }

        // Where `kaarne --stop` records
        // that a person asked for a stop. Beside daemon-process.json /
        // daemon-stdout.log; KAARNE_DAEMON_CONTROL_LOG names the whole file
        // instead (the tests' redirect, and an operator's).
        [[nodiscard]] std::filesystem::path daemon_control_log_path()
        {
            if (const auto override_path = brand_env("DAEMON_CONTROL_LOG"); override_path && !override_path->empty())
            {
                return path_from_utf8(*override_path);
            }
            return Orchestrator::kaarne_home_dir() / "daemon-control.log";
        }

        // "2026-10-05T19:12:03.123Z".
        [[nodiscard]] std::string utc_stamp_ms()
        {
            const auto now = std::chrono::system_clock::now();
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
            char head[32] = "unknown-time";
            const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
            std::tm utc{};
            if (Platform::utc_tm(seconds, utc))
            {
                std::strftime(head, sizeof(head), "%Y-%m-%dT%H:%M:%S", &utc);
            }
            char out[48];
            std::snprintf(out, sizeof(out), "%s.%03dZ", head, static_cast<int>(ms % 1000));
            return out;
        }

        // daemon-control.log now has two
        // writers that can wake in the same millisecond (a --stop's closing
        // line and the witness's daemon-ended line). An std::ofstream in
        // append mode is a seek-to-end followed by a write on MSVC, so a line
        // written in between can be overwritten. Platform::LogFile's append
        // mode (FILE_APPEND_DATA only / O_APPEND) lands every write at the
        // current end atomically, any process; the whole text is ONE write.
        // Creates the parent directory. False on any failure.
        [[nodiscard]] bool append_text_atomically(const std::filesystem::path& path, const std::string& text)
        {
            try
            {
                std::error_code ec;
                if (path.has_parent_path())
                {
                    std::filesystem::create_directories(path.parent_path(), ec);
                }
                int error = 0;
                const auto file = Platform::LogFile::open(path, Platform::LogFile::Mode::append, error);
                return file.valid() && file.write(text.data(), text.size());
            }
            catch (...)
            {
                return false;
            }
        }

        // The helpers below were inside the Windows-only block; they are portable and the POSIX
        // --detach/--stop arm uses them too. Moved here unchanged.
        // Where the --detach parent probes: the bind address, unless it is
        // a wildcard, in which case loopback reaches it.
        [[nodiscard]] std::string probe_host()
        {
            const std::string bind = brand_env("HTTP_BIND").value_or("127.0.0.1");
            if (bind.empty() || bind == "0.0.0.0" || bind == "::" || bind == "[::]")
            {
                return "127.0.0.1";
            }
            return bind;
        }

        // Append-only, written by the --stop process itself (never the
        // daemon), best effort: a failure costs one stderr warning and
        // nothing else -- it never changes what --stop does or returns.
        // Carries no token and no environment.
        class StopLog
        {
        public:
            explicit StopLog(std::filesystem::path path, std::string label = brand_command("--stop")) : path_(std::move(path)), label_(std::move(label)) {}

            [[nodiscard]] const std::filesystem::path& path() const { return path_; }

            void line(const std::string& text)
            {
                // One atomic append (see append_text_atomically).
                const bool ok = append_text_atomically(path_, utc_stamp_ms() + ' ' + text + '\n');
                if (!ok && !warned_)
                {
                    warned_ = true;
                    std::cerr << label_ << ": warning -- could not append to " << utf8_string(path_)
                              << " (the stop itself is unaffected)" << std::endl;
                }
            }

        private:
            std::filesystem::path path_;
            std::string label_;
            bool warned_ = false;
        };

        // The parent's pid (from a process snapshot) and image file name
        // ("cmd.exe" when scripts/dev/run-live-server.bat launched us). Either may be
        // unknown; a dead parent's pid may even have been reused -- it is
        // a pointer for a human, not an identity.
        struct ParentInfo
        {
            std::uint32_t pid = 0;
            std::string image = "unknown";
        };

        // Built on Platform::ProcessTable (the snapshot walk for our own parent, then the
        // parent's image). The image is now read without the old MAX_PATH ceiling.
        [[nodiscard]] ParentInfo own_parent_info()
        {
            ParentInfo info;
            info.pid = static_cast<std::uint32_t>(Platform::current_parent_pid().value_or(0));
            if (info.pid != 0)
            {
                if (const auto image = Platform::process_image_path(info.pid); !image.empty())
                {
                    info.image = utf8_string(path_from_utf8(image).filename());
                }
            }
            return info;
        }

        [[nodiscard]] std::uint32_t self_pid()
        {
            return static_cast<std::uint32_t>(Platform::current_pid());
        }

        void sleep_ms(int ms)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }

        constexpr std::uintmax_t kStdoutLogRotateBytes = 10ull * 1024 * 1024;
        constexpr auto kDetachReadyBudget = std::chrono::seconds(120);

        struct DetachResult
        {
            int exit_code = 1;
            std::optional<std::uint32_t> pid; // the daemon serving the port afterwards, when known
            bool already_running = false;
            std::string server_log; // from the new daemon's record, when it wrote one
        };

        // May THIS process (its own
        // KAARNE_HOME) stop the daemon on `port`? See DaemonControl.hpp.
        struct StopAuthority
        {
            bool authorized = false;
            std::string basis = "none"; // "home" (published home is ours) | "record" (our record names it) | "none"
            std::filesystem::path own_home;
            std::optional<std::filesystem::path> daemon_home; // what the port's daemon publishes
        };

        [[nodiscard]] StopAuthority stop_authority(int port, const std::optional<DaemonRecord>& record)
        {
            StopAuthority authority;
            authority.own_home = Orchestrator::kaarne_home_dir();
            authority.daemon_home = published_daemon_home(port);
            if (authority.daemon_home)
            {
                // The daemon says whose it is: that is the whole answer, a
                // record in our home (copied, stale) cannot outvote it.
                authority.authorized = same_home(*authority.daemon_home, authority.own_home);
                authority.basis = authority.authorized ? "home" : "none";
                return authority;
            }
            // A daemon that publishes no home (a build older than this task):
            // our own daemon-process.json must name it -- the live process
            // (pid + creation time) that is this port's listener.
            if (record && record->port == port && record_process_is_live(*record))
            {
                const auto listeners = listening_pids(port);
                if (listeners.empty() || std::find(listeners.begin(), listeners.end(), record->pid) != listeners.end())
                {
                    authority.authorized = true;
                    authority.basis = "record";
                }
            }
            return authority;
        }

        [[nodiscard]] std::string refusal_text(const std::string& who, int port, const StopAuthority& authority)
        {
            return who + ": refused -- the daemon on port " + std::to_string(port) + " does not belong to this KAARNE_HOME ("
                + utf8_string(authority.own_home) + "): "
                + (authority.daemon_home ? "it serves KAARNE_HOME " + utf8_string(*authority.daemon_home)
                                         : std::string("no live daemon-process.json there names it"))
                + ". Nothing was signalled. Stop a daemon from the KAARNE_HOME it was started with; `--force` overrides this check "
                  "(logged as forced).";
        }

#ifdef _WIN32
        [[nodiscard]] std::uint64_t filetime_value(const FILETIME& ft)
        {
            return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        }

        [[nodiscard]] std::uint64_t process_creation_time(HANDLE process)
        {
            FILETIME created{};
            FILETIME exited{};
            FILETIME kernel{};
            FILETIME user{};
            if (!GetProcessTimes(process, &created, &exited, &kernel, &user))
            {
                return 0;
            }
            return filetime_value(created);
        }

        // A handle to the process `record` names, with `access` (plus
        // PROCESS_QUERY_LIMITED_INFORMATION), only if it is still running
        // AND its creation time matches -- the same process that wrote the
        // record, never a stranger that reused its pid. nullptr otherwise.
        [[nodiscard]] HANDLE open_record_process(const DaemonRecord& record, DWORD access)
        {
            if (record.pid == 0 || record.creation_time == 0)
            {
                return nullptr;
            }
            HANDLE process = OpenProcess(access | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, record.pid);
            if (process == nullptr)
            {
                return nullptr;
            }
            DWORD code = 0;
            if (!GetExitCodeProcess(process, &code) || code != STILL_ACTIVE || process_creation_time(process) != record.creation_time)
            {
                CloseHandle(process);
                return nullptr;
            }
            return process;
        }


        [[nodiscard]] std::wstring widen(const std::string& utf8)
        {
            return path_from_utf8(utf8).wstring();
        }

        // Case-insensitive file name (no directory) of a process's image,
        // empty on failure.
        [[nodiscard]] std::wstring image_file_name_upper(HANDLE process)
        {
            std::vector<wchar_t> buffer(MAX_PATH);
            DWORD size = static_cast<DWORD>(buffer.size());
            if (!QueryFullProcessImageNameW(process, 0, buffer.data(), &size))
            {
                return {};
            }
            std::wstring name = std::filesystem::path(std::wstring(buffer.data(), size)).filename().wstring();
            std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return static_cast<wchar_t>(towupper(c)); });
            return name;
        }

        // A daemon --stop / --restart waits for, held by handle from before
        // anything is sent (a pid cannot be reused while the handle is open).
        struct Target
        {
            std::uint32_t pid = 0;
            HANDLE process = nullptr;
            DWORD exit_code = STILL_ACTIVE;
        };

        void close_targets(std::vector<Target>& targets)
        {
            for (auto& target : targets)
            {
                if (target.process != nullptr)
                {
                    CloseHandle(target.process);
                    target.process = nullptr;
                }
            }
        }

        [[nodiscard]] std::vector<std::uint32_t> target_pid_list(const std::vector<Target>& targets)
        {
            std::vector<std::uint32_t> pids;
            for (const auto& target : targets)
            {
                pids.push_back(target.pid);
            }
            return pids;
        }

        // The targets are the
        // record's daemon (identity-checked by creation time) PLUS every
        // process of this same image name LISTENING on the port. A daemon
        // that the record did not name (a second instance, or a record
        // overwritten by another port's daemon) is stopped too, because the
        // event name is shared, and is named and waited for like the rest. Listeners of another image are not Kaarne daemons: the
        // stop event cannot reach them, so they are neither waited on nor
        // reported as stopped. Shared by --stop and --restart.
        [[nodiscard]] std::vector<Target> collect_targets(int port, const std::optional<DaemonRecord>& record, std::optional<DaemonRecord>& matching)
        {
            std::vector<Target> targets;
            if (record && record->port == port)
            {
                if (HANDLE process = open_record_process(*record, SYNCHRONIZE); process != nullptr)
                {
                    matching = record;
                    targets.push_back({record->pid, process});
                }
            }
            const std::wstring own_image = image_file_name_upper(GetCurrentProcess());
            for (const auto pid : listening_pids(port))
            {
                if (pid == 0 || pid == self_pid() || std::any_of(targets.begin(), targets.end(), [pid](const Target& t) { return t.pid == pid; }))
                {
                    continue;
                }
                HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                if (process == nullptr)
                {
                    continue;
                }
                if (own_image.empty() || image_file_name_upper(process) != own_image)
                {
                    CloseHandle(process);
                    continue;
                }
                targets.push_back({pid, process});
            }
            return targets;
        }

        // The named stop event of `port`: whether it exists, or (`set`)
        // setting it. `error` gets the OS error of a failed set.
        enum class StopEvent
        {
            absent,
            present,
            sent,
            send_failed,
        };
        [[nodiscard]] StopEvent touch_stop_event(const ControlTarget& target, bool set, unsigned long* error = nullptr)
        {
            HANDLE event = OpenEventW(set ? EVENT_MODIFY_STATE : SYNCHRONIZE, FALSE, stop_event_name(target).c_str());
            if (event == nullptr)
            {
                return StopEvent::absent;
            }
            const bool sent = set && SetEvent(event) != FALSE;
            const unsigned long send_error = set && !sent ? static_cast<unsigned long>(GetLastError()) : 0;
            CloseHandle(event);
            if (error != nullptr)
            {
                *error = send_error;
            }
            return !set ? StopEvent::present : sent ? StopEvent::sent : StopEvent::send_failed;
        }
        [[nodiscard]] StopEvent touch_stop_event(int port, bool set, unsigned long* error = nullptr)
        {
            return touch_stop_event(http_daemon_target(port), set, error);
        }

        // --restart adopts the replaced daemon's launch
        // context in its OWN (short-lived, single-threaded CLI) process just
        // before it runs the --detach logic, so the new daemon inherits the
        // same database / web root / bind / home: every launch_env_names()
        // entry becomes what the record says (absent there = unset), and the
        // working directory becomes the recorded one. Everything else (PATH,
        // tokens the daemon reads from its config) stays this process's own.
        // Returns a warning for the console, empty when all of it applied.
        [[nodiscard]] std::string apply_launch_context(const DaemonRecord& record)
        {
            replay_launch_env(record);
            if (record.cwd.empty())
            {
                return {};
            }
            std::error_code ec;
            std::filesystem::current_path(path_from_utf8(record.cwd), ec);
            return ec ? "the recorded working directory " + record.cwd + " is unusable (" + ec.message()
                    + "); the daemon starts in this process's working directory"
                      : std::string();
        }

        // The record's own daemon, pinned for the --restart kill fallback
        // through Platform::ProcessHandle: opened BEFORE the stop is sent,
        // kept only if its start token is the record's creation time and its
        // image file name is this executable's. Never a listener the record
        // does not name, never anything found by name.
        [[nodiscard]] std::optional<Platform::ProcessHandle> pin_record_daemon(const DaemonRecord& record)
        {
            auto handle = Platform::ProcessHandle::open_for_stop(static_cast<long long>(record.pid));
            if (!handle || record.creation_time == 0 || handle->start_token() != std::optional<unsigned long long>(record.creation_time))
            {
                return std::nullopt;
            }
            const auto image = handle->image_path();
            const auto own = Platform::self_exe();
            if (!image || own.empty())
            {
                return std::nullopt;
            }
            const std::string image_name = utf8_string(path_from_utf8(*image).filename());
            const std::string own_name = utf8_string(own.filename());
            // One name -- is_main_binary_name knows kaarne only, so a daemon running under an old image name is
            // never pinned here for the kill fallback (the graceful stop still reaches it by its port).
            if (!Platform::same_image_path(image_name, own_name) && !(is_main_binary_name(image_name) && is_main_binary_name(own_name)))
            {
                return std::nullopt;
            }
            return std::move(*handle);
        }

        constexpr DWORD kStopExitBudgetMs = 30000;

        // Creates `stdout_log`'s directory and
        // rotates it past kStdoutLogRotateBytes. Extracted unchanged from
        // detach_daemon so the model host's --detach does the same.
        void prepare_stdout_log(const std::filesystem::path& stdout_log)
        {
            std::error_code ec;
            std::filesystem::create_directories(stdout_log.parent_path(), ec);
            if (file_size_or_zero(stdout_log) > kStdoutLogRotateBytes)
            {
                // One generation, like Storage's dump rotation keeps a bounded
                // set: the previous log survives as .1, older ones go.
                auto rotated = stdout_log;
                rotated += ".1";
                MoveFileExW(stdout_log.wstring().c_str(), rotated.wstring().c_str(), MOVEFILE_REPLACE_EXISTING);
            }
        }

        struct LaunchedChild
        {
            unsigned long pid = 0;
            void* process = nullptr;           // the creation handle (the caller closes it), or null when not kept
            unsigned long long start_token = 0; // read while the handle was still open (0 = unreadable)
            bool relayed = false;               // started through the WMI relay, in the baseline environment
        };

        // ---- The WMI relay. See DaemonControl.hpp. ----

        // Sets (or, with an empty value, clears) the variable the daemon reads back as /api/version job.detachMode. The new
        // spelling only (the old one is no longer cleared).
        void set_detach_mode_env(const std::string& mode)
        {
            const std::string name = brand_env_new_name(kDetachModeEnv);
            (void)(mode.empty() ? Platform::unset_process_env(name) : Platform::set_process_env(name, mode));
        }

        // What the relay passes on: the startup snapshot (Platform::Environment -- no second live enumeration),
        // with the launch_env_names() read live over it (--restart applies the replaced daemon's values after startup).
        // The relay's own filter (detach_relay_env_entries) then keeps what it carries. A launch name unset
        // since startup leaves the list, or a stale value would decide the daemon's roots.
        // The profile variables stay as the snapshot has them: it holds them as UTF-8.
        [[nodiscard]] std::vector<std::pair<std::string, std::string>> relay_environment()
        {
            std::vector<std::pair<std::string, std::string>> entries;
            for (auto& entry : Platform::startup_environment())
            {
                entries.emplace_back(std::move(entry.name), std::move(entry.value));
            }
            for (const auto& name : launch_env_names())
            {
                const auto value = getenv_string(name.c_str());
                const auto named = [](std::string wanted) {
                    return [wanted = std::move(wanted)](const auto& entry) {
                        return Platform::env_names_equal(entry.first, wanted, Platform::native_env_name_case());
                    };
                };
                std::erase_if(entries, named(name));
                if (value)
                {
                    entries.emplace_back(name, *value);
                }
            }
            return entries;
        }

        constexpr auto kRelayWmiBudget = std::chrono::milliseconds(20000);
        constexpr auto kRelayResultBudget = std::chrono::milliseconds(25000);

        [[nodiscard]] std::optional<nlohmann::json> read_relay_answer(const std::filesystem::path& result_file)
        {
            std::ifstream in(result_file, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            std::stringstream text;
            text << in.rdbuf();
            auto parsed = nlohmann::json::parse(text.str(), nullptr, false);
            if (!parsed.is_object())
            {
                return std::nullopt;
            }
            return parsed;
        }

        // Starts the child through the WMI relay. nullopt (with `failure` set) means the caller falls back to the in-job launch.
        [[nodiscard]] std::optional<LaunchedChild> launch_through_wmi_relay(
            const std::vector<std::string>& child_args, const std::filesystem::path& stdout_log, std::string& failure)
        {
            const auto exe = Platform::self_exe();
            if (exe.empty())
            {
                failure = "the executable path is unknown";
                return std::nullopt;
            }
            const std::filesystem::path dir = Orchestrator::kaarne_home_dir();
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            const std::string tag = std::to_string(self_pid()) + "-" + std::to_string(system_now_ms());
            const std::filesystem::path spec_file = dir / ("detach-relay-" + tag + ".spec.json");
            const std::filesystem::path result_file = dir / ("detach-relay-" + tag + ".result.json");
            const auto cleanup = [&] {
                std::error_code remove_ec;
                std::filesystem::remove(spec_file, remove_ec);
                std::filesystem::remove(result_file, remove_ec);
            };

            DetachRelaySpec spec;
            spec.env = detach_relay_env_entries(relay_environment());
            spec.stdout_log = stdout_log;
            spec.mode = kDetachModeRelay;
            spec.child_args = child_args;
            spec.expect_data_root = resolve_data_root_from_env().dir;
            spec.expect_home = utf8_string(dir);
            {
                std::ofstream out(spec_file, std::ios::binary | std::ios::trunc);
                out << detach_relay_spec_json(spec);
                if (!out)
                {
                    failure = "could not write " + utf8_string(spec_file);
                    cleanup();
                    return std::nullopt;
                }
            }

            Platform::CommandSpec command;
            command.program = utf8_string(exe);
            for (const auto& arg : detach_relay_command_args(spec_file, result_file))
            {
                command.args.emplace_back(arg);
            }
            std::error_code cwd_ec;
            const auto cwd = std::filesystem::current_path(cwd_ec);
            const auto started = Platform::start_process_outside_job(
                Platform::render_windows_command_line(command), cwd_ec ? std::filesystem::path() : cwd, kRelayWmiBudget);
            if (!started.ok)
            {
                failure = started.error;
                cleanup();
                return std::nullopt;
            }

            const unsigned long long relay_token = Platform::start_token_of_any(started.pid).value_or(0);
            const auto deadline = std::chrono::steady_clock::now() + kRelayResultBudget;
            std::optional<nlohmann::json> answer;
            for (bool relay_gone = false; !answer && !relay_gone && std::chrono::steady_clock::now() < deadline; sleep_ms(25))
            {
                answer = read_relay_answer(result_file);
                if (!answer && relay_token != 0 && !Platform::is_same_process_alive(started.pid, relay_token))
                {
                    relay_gone = true;
                    answer = read_relay_answer(result_file); // written just before it exited
                }
            }
            cleanup();
            const std::string relay_text = "the relay (pid " + std::to_string(started.pid) + ")";
            if (!answer)
            {
                failure = relay_text + " produced no answer";
                return std::nullopt;
            }
            if (answer->contains("error") && answer->at("error").is_string())
            {
                failure = relay_text + " reported: " + answer->at("error").get<std::string>();
                return std::nullopt;
            }
            const auto pid = answer->contains("pid") && answer->at("pid").is_number_unsigned() ? answer->at("pid").get<unsigned long>() : 0UL;
            if (pid == 0)
            {
                failure = relay_text + " reported no daemon pid";
                return std::nullopt;
            }
            void* child = Platform::open_process_for_wait(static_cast<long long>(pid));
            if (child == nullptr)
            {
                failure = "the relayed process (pid " + std::to_string(pid) + ") cannot be opened";
                return std::nullopt;
            }
            return LaunchedChild{pid, child, Platform::start_token_of_any(static_cast<long long>(pid)).value_or(0), true};
        }

        // A relayed daemon whose data root is not this launcher's must not stay up as if all were well. It
        // is stopped by (pid, start token), the process this launch started; a guard on its stop path would refuse a --stop
        // from this home when its own differs. The answer goes into the error text.
        [[nodiscard]] std::string stop_relayed_daemon(const LaunchedChild& launched)
        {
            const std::string pid_text = "pid " + std::to_string(launched.pid);
            auto handle = Platform::ProcessHandle::open_for_stop(static_cast<long long>(launched.pid));
            if (!handle || launched.start_token == 0 || handle->start_token() != std::optional<unsigned long long>(launched.start_token))
            {
                return "it could not be identified, so it is still running: stop " + pid_text + " yourself";
            }
            return handle->terminate().ok
                ? "it was stopped (" + pid_text + ")"
                : "stopping it failed, so it is still running: stop " + pid_text + " yourself";
        }

        // The CreateProcessW half of --detach,
        // extracted unchanged from detach_daemon (same flags, same two
        // inherited handles, same breakaway attempt) so the model host's
        // `run --detach` launches its child exactly the way the http daemon
        // is launched. `label` prefixes every message ("kaarne --detach"),
        // `what` names the child in the job warning ("daemon"), `header` is
        // the line written to the stdout log first. nullopt after the error
        // went to `err`.
        [[nodiscard]] std::optional<LaunchedChild> launch_detached_child(const std::vector<std::string>& child_args,
            const std::filesystem::path& stdout_log, const std::string& header, const std::string& label, const std::string& what,
            std::ostream& err, bool keep_process_handle = true, const std::string& forced_mode = {})
        {
            const auto exe = Platform::self_exe();
            if (exe.empty())
            {
                err << label << ": GetModuleFileNameW failed error=" << GetLastError() << std::endl;
                return std::nullopt;
            }
            // The child's argv as a Platform::CommandSpec,
            // rendered once (CommandLineToArgvW-exact quoting -- the same bytes
            // this file's quote_windows_arg produces for each widened argument;
            // tests/command_spec_test.cpp proves it).
            Platform::CommandSpec child_command;
            child_command.program = utf8_string(exe);
            for (const auto& arg : child_args)
            {
                child_command.args.emplace_back(arg);
            }
            std::wstring command_line = widen(Platform::render_windows_command_line(child_command));
            // `forced_mode` is the WMI relay's own call (it already is the escape: no second relay).
            const bool relay_allowed = forced_mode.empty() && detach_relay_enabled();

            SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
            HANDLE log_handle = CreateFileW(stdout_log.wstring().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                &inheritable, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (log_handle == INVALID_HANDLE_VALUE)
            {
                err << label << ": cannot open " << utf8_string(stdout_log) << " error=" << GetLastError() << std::endl;
                return std::nullopt;
            }
            HANDLE nul_handle = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, 0, nullptr);
            if (nul_handle == INVALID_HANDLE_VALUE)
            {
                const DWORD nul_error = GetLastError();
                CloseHandle(log_handle);
                err << label << ": cannot open NUL error=" << nul_error << std::endl;
                return std::nullopt;
            }
            {
                DWORD written = 0;
                WriteFile(log_handle, header.data(), static_cast<DWORD>(header.size()), &written, nullptr);
            }

            // Exactly these two handles are inherited -- never a console handle,
            // never anything else this process happens to hold inheritable.
            HANDLE inherited[2] = {log_handle, nul_handle};
            SIZE_T attr_size = 0;
            InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
            std::vector<std::byte> attr_storage(attr_size);
            auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
            if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size)
                || !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr))
            {
                const DWORD attr_error = GetLastError();
                CloseHandle(log_handle);
                CloseHandle(nul_handle);
                err << label << ": handle-list attribute setup failed error=" << attr_error << std::endl;
                return std::nullopt;
            }
            STARTUPINFOEXW startup{};
            startup.StartupInfo.cb = sizeof(startup);
            startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            startup.StartupInfo.hStdInput = nul_handle;
            startup.StartupInfo.hStdOutput = log_handle;
            startup.StartupInfo.hStdError = log_handle;
            // Without this the list built above
            // was never attached (EXTENDED_STARTUPINFO_PRESENT with a null
            // lpAttributeList), so the daemon inherited every inheritable handle.
            startup.lpAttributeList = attrs;

            // CREATE_NO_WINDOW: a console of its own that has no window, so
            // there is nothing to close. NOT DETACHED_PROCESS (no console at
            // all): logoff/shutdown console events must still reach
            // on_console_ctrl. CREATE_NEW_PROCESS_GROUP: nothing aimed at the
            // launching shell's process group reaches it.
            const DWORD base_flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | EXTENDED_STARTUPINFO_PRESENT;
            BOOL in_job = FALSE;
            IsProcessInJob(GetCurrentProcess(), nullptr, &in_job);
            PROCESS_INFORMATION info{};
            bool stayed_in_job = false;
            BOOL created = FALSE;
            DWORD create_error = 0;
            // The breakaway create succeeded, so a job allowed it -- but the child may still be in another one.
            bool breakaway_allowed = false;
            // What the daemon reports as /api/version job.detachMode (it reads it from its environment).
            set_detach_mode_env(!forced_mode.empty() ? forced_mode : (in_job ? kDetachModeBreakaway : kDetachModeNone));
            if (in_job)
            {
                // The launching shell's job (an IDE, a terminal, a CI runner)
                // may kill everything in it when it closes -- exactly the
                // failure this flag exists to remove. Leave it when allowed.
                created = CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE, base_flags | CREATE_BREAKAWAY_FROM_JOB | CREATE_SUSPENDED,
                    nullptr, nullptr, &startup.StartupInfo, &info);
                create_error = created ? 0 : GetLastError();
                stayed_in_job = !created;
                // With NESTED jobs a breakaway only leaves the jobs that
                // allow it and stops at the first one up the chain that does not (an app's session job around a
                // node/libuv shell's job): CreateProcessW succeeds and the child is still in a job. So ask the child,
                // before it runs a single instruction. Still in a job (or the question failed): the never-resumed child
                // is ended through its own creation handle -- nothing of it ran, no singleton, no record, no log line --
                // and the launch goes on exactly as if the breakaway had been refused: the relay, else the in-job warning.
                if (created)
                {
                    breakaway_allowed = true;
                    if (!Platform::resume_if_outside_every_job(info.hProcess, info.hThread))
                    {
                        created = FALSE;
                        stayed_in_job = true;
                    }
                }
            }
            // breakaway refused -- this job (a launching app's session job, say) takes the child with it when
            // it closes. Ask WMI to start the relay, which is outside the job (DaemonControl.hpp); it answers with the
            // child's pid, and everything below treats that child exactly like one CreateProcessW returned.
            std::optional<LaunchedChild> relayed;
            if (!created && relay_allowed)
            {
                std::string failure;
                relayed = launch_through_wmi_relay(child_args, stdout_log, failure);
                if (relayed)
                {
                    info.hProcess = relayed->process;
                    info.dwProcessId = relayed->pid;
                    created = 1;
                    stayed_in_job = false;
                }
                else
                {
                    err << label << ": warning -- the WMI relay could not start the " << what << " (" << failure
                        << "); starting it in the job instead" << std::endl;
                }
            }
            if (!created)
            {
                if (stayed_in_job)
                {
                    set_detach_mode_env(kDetachModeInJob);
                }
                // A job that allowed the breakaway still lets go (a libuv shell's job kills on close); the
                // daemon then stays only in the job that refused it.
                created = CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE, base_flags | (breakaway_allowed ? CREATE_BREAKAWAY_FROM_JOB : 0),
                    nullptr, nullptr, &startup.StartupInfo, &info);
                create_error = created ? 0 : GetLastError();
            }
            set_detach_mode_env({});
            DeleteProcThreadAttributeList(attrs);
            CloseHandle(log_handle);
            CloseHandle(nul_handle);
            if (!created)
            {
                err << label << ": CreateProcessW failed error=" << create_error << std::endl;
                return std::nullopt;
            }
            if (info.hThread != nullptr)
            {
                CloseHandle(info.hThread);
            }
            // Parent pid pin (Mcp/DaemonJobTrace.hpp has the design): this launcher (or relay) exits within
            // seconds while the child lives for days, and its pid stays the child's parent pid for ever. A handle on this
            // process in the child's handle table keeps that number from being handed to a stranger while the child lives,
            // also when this process is gone before the child reaches main. Only for a child THIS process created: a
            // relayed child's parent is the relay, which made this same call for it.
            if (!relayed)
            {
                if (const long long lend_error = Platform::lend_own_process_handle(info.hProcess); lend_error != 0)
                {
                    err << label << ": warning -- could not reserve this launcher's pid number for the " << what << " (pid " << info.dwProcessId
                        << ", error " << lend_error << "); its startup line says whether it holds its parent (parentPinned=...)" << std::endl;
                }
            }
            if (relayed)
            {
                err << label << ": note -- this shell runs inside a job object that does not allow breakaway; the " << what << " (pid "
                    << info.dwProcessId << ") was started through the WMI relay instead, outside that job" << std::endl;
            }
            if (stayed_in_job)
            {
                err << label << ": warning -- this shell runs inside a job object that does not allow breakaway, so the " << what << " (pid "
                    << info.dwProcessId << ") stays in that job; if whatever owns the job kills it on close, the " << what << " goes with it"
                    << std::endl;
            }
            LaunchedChild launched{
                info.dwProcessId, info.hProcess, Platform::start_token_of_any(static_cast<long long>(info.dwProcessId)).value_or(0), relayed.has_value()};
            if (!keep_process_handle)
            {
                CloseHandle(info.hProcess); // identity from here on: (pid, start token)
                launched.process = nullptr;
            }
            return launched;
        }

        // Once the daemon serves, the
        // launcher starts `kaarne.exe --witness-daemon <pid> <creationTime>`
        // the same way it started the daemon, then exits. The witness's parent
        // is this launcher, not the daemon, so it is outside the daemon's
        // tree. Waits up to kWitnessConfirmMs for the witness to write its
        // record (so it watches by then). Returns the console line. Never
        // changes --detach's result: if the witness fails, --detach prints a
        // warning and still succeeds.
        constexpr int kWitnessConfirmMs = 5000;

        [[nodiscard]] std::string start_daemon_witness(std::uint32_t daemon_pid, std::uint64_t daemon_creation_time,
            const std::filesystem::path& stdout_log, std::ostream& err)
        {
            if (daemon_pid == 0 || daemon_creation_time == 0)
            {
                return "not started (the daemon's creation time could not be read)";
            }
            const std::string header = "[" + utc_stamp("%Y-%m-%d %H:%M:%SZ") + "] " + brand_command("--detach") + " (parent pid " + std::to_string(self_pid())
                + ") launching the death witness for daemon pid " + std::to_string(daemon_pid) + "\r\n";
            const auto launched = launch_detached_child(
                witness_child_args(daemon_pid, daemon_creation_time), stdout_log, header, brand_command("--detach"), "death witness", err, false);
            if (!launched)
            {
                return "not started (see the error above); this daemon's end will not be recorded";
            }
            const auto record_path = witness_record_path(Orchestrator::kaarne_home_dir(), daemon_pid);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kWitnessConfirmMs);
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (const auto record = read_witness_record(record_path); record && record->witness_pid == launched->pid
                    && record->daemon_creation_time == daemon_creation_time)
                {
                    return "pid=" + std::to_string(launched->pid) + " (records how this daemon ends in " + utf8_string(daemon_control_log_path())
                        + ")";
                }
                if (launched->start_token != 0 && !Platform::is_same_process_alive(static_cast<long long>(launched->pid), launched->start_token))
                {
                    return "pid=" + std::to_string(launched->pid) + " exited at once -- see " + utf8_string(daemon_control_log_path())
                        + "; this daemon's end will not be recorded";
                }
                sleep_ms(50);
            }
            return "pid=" + std::to_string(launched->pid) + " (started; it did not confirm within " + std::to_string(kWitnessConfirmMs / 1000)
                + " s)";
        }

        // The --detach work for one port, after argument parsing
        // (extracted so --restart runs the same code -- after
        // apply_launch_context, so this process's env/cwd ARE the replaced
        // daemon's). Prose goes to `out` / `err`.
        [[nodiscard]] DetachResult detach_daemon(int port, const std::vector<std::string>& child_args, std::ostream& out, std::ostream& err)
        {
            DetachResult result;
            auto record_path = daemon_record_path();
            const std::string host = probe_host();
            // Idempotent. "Already
            // running" is success (exit 0, nothing spawned), whichever signal
            // shows it: the record, the port singleton, or a Kaarne daemon
            // answering /api/version on the port. The record alone is advisory,
            // and it is exactly what a second daemon can slip past.
            const auto already_running = [&](const char* evidence, std::optional<std::uint32_t> pid) {
                out << (brand_command("--detach") + ": already running (pid ") << (pid ? std::to_string(*pid) : std::string("unknown")) << ") on port "
                    << port << " -- " << evidence << ("; nothing started.\n  stop it with:          " + brand_command("--stop") + " --port ") << port
                    << std::endl;
                result.exit_code = 0;
                result.pid = pid;
                result.already_running = true;
                return result;
            };
            // The owner's pid, preferring what the daemon itself says (/api/version
            // pid), then the record or the port's listener (port_owner_pid).
            const auto owner_pid = [&]() -> std::optional<std::uint32_t> {
                if (const auto probe = probe_version(host, port, 2); probe.pid)
                {
                    return probe.pid;
                }
                return port_owner_pid(port, self_pid());
            };
            if (const auto existing = read_daemon_record(record_path); existing && existing->port == port && record_process_is_live(*existing))
            {
                return already_running("daemon-process.json names a live daemon on this port", existing->pid);
            }
            if (singleton_held_elsewhere(port))
            {
                return already_running("another process holds the port singleton", owner_pid());
            }
            if (const auto probe = probe_version(host, port, 2); probe.answered)
            {
                return already_running(
                    "a Kaarne daemon answers /api/version on this port", probe.pid ? probe.pid : port_owner_pid(port, self_pid()));
            }

            record_path = daemon_record_path();

            const auto stdout_log = daemon_stdout_log_path();
            prepare_stdout_log(stdout_log);
            const std::uintmax_t stdout_offset = file_size_or_zero(stdout_log);
            const std::filesystem::path server_log = path_from_utf8(shared_server_log_path());
            const std::uintmax_t server_offset = file_size_or_zero(server_log);

            const std::string header = "[" + utc_stamp("%Y-%m-%d %H:%M:%SZ") + "] " + brand_command("--detach") + " (parent pid " + std::to_string(self_pid())
                + ") launching the detached daemon for port " + std::to_string(port) + "\r\n";
            const auto launched = launch_detached_child(child_args, stdout_log, header, brand_command("--detach"), "daemon", err);
            if (!launched)
            {
                return result;
            }
            const auto child_pid = launched->pid;
            const auto child = launched->process;

            const auto deadline = std::chrono::steady_clock::now() + kDetachReadyBudget;
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (WaitForSingleObject(child, 0) == WAIT_OBJECT_0)
                {
                    DWORD code = 0;
                    GetExitCodeProcess(child, &code);
                    CloseHandle(child);
                    if (code == static_cast<DWORD>(kExitSingleton))
                    {
                        // Two launchers raced past the checks above at the same
                        // moment and the other one's daemon won the singleton.
                        // One daemon serves the port, which is what we wanted.
                        return already_running("this launch lost the port singleton to a concurrent start", owner_pid());
                    }
                    err << (brand_command("--detach") + ": the daemon (pid ") << child_pid << ") exited with code " << code << " before it served /api/status\n";
                    print_tail(err, "daemon stdout/stderr", stdout_log, stdout_offset);
                    print_tail(err, "server.log", server_log, server_offset);
                    err << std::flush;
                    return result;
                }
                auto record = read_daemon_record(record_path);
                bool record_names_child = record && record->pid == child_pid && record->port == port;
                // A child that answers /api/version with its
                // own pid is up even when it skipped writing the record
                // (another port's live daemon owns daemon-process.json in
                // this KAARNE_HOME) -- before, that waited the whole budget.
                const bool child_answers = !record_names_child && [&] {
                    const auto probe = probe_version(host, port, 2);
                    return probe.answered && probe.pid == std::optional<std::uint32_t>(child_pid);
                }();
                if (child_answers)
                {
                    // It answers a moment before on_bound's record write
                    // lands; give that write a chance, so a record that is
                    // merely late is not reported as a skipped one.
                    for (int i = 0; i < 20 && !record_names_child; ++i)
                    {
                        sleep_ms(100);
                        record = read_daemon_record(record_path);
                        record_names_child = record && record->pid == child_pid && record->port == port;
                    }
                }
                if (record_names_child || child_answers)
                {
                    httplib::Client client(host, port);
                    client.set_connection_timeout(2);
                    client.set_read_timeout(5);
                    if (auto res = client.Get("/api/status"))
                    {
                        // The creation time from the handle we still
                        // hold (the pid cannot have been reused while it is open).
                        const std::uint64_t child_created = launched->start_token != 0 ? launched->start_token : process_creation_time(child);
                        CloseHandle(child);
                        // The relay checked before the launch; this is the daemon's own word. /api/status
                        // takes a token this launcher may not have, so it is the line the daemon prints at start.
                        if (launched->relayed)
                        {
                            std::string printed_text;
                            for (const auto& line : lines_since(stdout_log, stdout_offset, 1, {std::string(kDataRootMarker)}))
                            {
                                printed_text += line + "\n";
                            }
                            const auto printed = daemon_printed_data_root(printed_text);
                            const std::string expected = resolve_data_root_from_env().dir;
                            if (!printed)
                            {
                                err << (brand_command("--detach") + ": warning -- the relayed daemon (pid ") << child_pid << ") printed no data root line, so it "
                                    << "is unconfirmed that it uses " << expected << "; check dataRoot in /api/status" << std::endl;
                            }
                            else if (!same_data_root_path(*printed, expected))
                            {
                                err << (brand_command("--detach") + ": the relayed daemon uses data root ") << *printed << " but this launcher resolved " << expected
                                    << "; " << stop_relayed_daemon(*launched) << ". Check " << *printed << " for what it wrote." << std::endl;
                                return result;
                            }
                        }
                        const std::string witness = start_daemon_witness(child_pid, child_created, stdout_log, err);
                        result.exit_code = 0;
                        result.pid = child_pid;
                        result.server_log = record_names_child ? record->server_log : std::string();
                        out << "Kaarne daemon detached: pid=" << child_pid << " port=" << port << " (http://" << host << ":" << port
                            << "/api/status answered HTTP " << res->status << ")\n"
                            << "  server.log:            "
                            << (result.server_log.empty() ? std::string("unknown (no record names this daemon)") : result.server_log) << "\n"
                            << "  stdout/stderr:         " << utf8_string(stdout_log) << "\n"
                            << "  record:                "
                            << (record_names_child ? utf8_string(record_path) : std::string("not written (another daemon's record is live)"))
                            << "\n"
                            << "  death witness:         " << witness << "\n"
                            << ("  stop it with:          " + brand_command("--stop") + " --port ") << port << std::endl;
                        return result;
                    }
                }
                sleep_ms(250);
            }
            CloseHandle(child);
            err << (brand_command("--detach") + ": the daemon (pid ") << child_pid << ") did not serve /api/status within "
                << std::chrono::duration_cast<std::chrono::seconds>(kDetachReadyBudget).count()
                << (" s. It is still running and was NOT stopped -- check the logs below, then `" + brand_command("--stop") + " --port ") << port
                << "` if it should not be up.\n";
            print_tail(err, "daemon stdout/stderr", stdout_log, stdout_offset);
            print_tail(err, "server.log", server_log, server_offset);
            err << std::flush;
            result.pid = child_pid;
            return result;
        }

        // Where the stop ticket goes: the home the daemon reads it from.
        [[nodiscard]] std::filesystem::path ticket_home_for(const StopAuthority& authority)
        {
            return authority.daemon_home ? *authority.daemon_home : authority.own_home;
        }

        // The stop ticket first, then the event (the daemon reads the ticket
        // only after the event, so it is always on disk by then).
        [[nodiscard]] StopEvent send_stop_with_ticket(
            int port, const std::filesystem::path& ticket_home, bool forced, unsigned long* error, std::string& ticket_error)
        {
            ticket_error.clear();
            if (!write_stop_ticket(ticket_home, StopTicket{port, self_pid(), system_now_ms(), forced}))
            {
                ticket_error = "could not write the stop ticket " + utf8_string(stop_ticket_path(ticket_home, port));
                return StopEvent::send_failed;
            }
            return touch_stop_event(port, true, error);
        }

        // A ticket the daemon did not consume (it was gone already, or is an
        // older build) must not linger for a later daemon on this port.
        void remove_leftover_ticket(const std::filesystem::path& ticket_home, int port)
        {
            std::error_code ec;
            std::filesystem::remove(stop_ticket_path(ticket_home, port), ec);
        }
#else
        // ---- The POSIX arm of --detach / --stop and the model host's
        // detach/stop, on Platform::Daemon (spawn) and Platform::ProcessTable (identity-proven SIGTERM). Same
        // messages, logs and exit codes as the Windows arm wherever the mechanism allows. ----

        constexpr auto kStopExitBudget = std::chrono::milliseconds(30000);

        // The Windows arm's rotation, with a rename.
        void prepare_stdout_log(const std::filesystem::path& stdout_log)
        {
            std::error_code ec;
            std::filesystem::create_directories(stdout_log.parent_path(), ec);
            if (file_size_or_zero(stdout_log) > kStdoutLogRotateBytes)
            {
                auto rotated = stdout_log;
                rotated += ".1";
                std::filesystem::rename(stdout_log, rotated, ec);
            }
        }

        // The Windows arm's LaunchedChild shape, so detach_process is one body on both OSes. `process` is always
        // null here: identity from the start is (pid, start token).
        struct LaunchedChild
        {
            unsigned long pid = 0;
            void* process = nullptr;
            unsigned long long start_token = 0;
        };

        [[nodiscard]] std::optional<LaunchedChild> launch_detached_child(const std::vector<std::string>& child_args,
            const std::filesystem::path& stdout_log, const std::string& header, const std::string& label, const std::string& what,
            std::ostream& err, bool keep_process_handle = true, const std::string& forced_mode = {})
        {
            (void)keep_process_handle;
            (void)forced_mode; // the Windows arm's job-relay marker; POSIX has no job objects
            const auto exe = Platform::self_exe();
            if (exe.empty())
            {
                err << label << ": cannot read this executable's own path (/proc/self/exe)" << std::endl;
                return std::nullopt;
            }
            Platform::CommandSpec child_command;
            child_command.program = utf8_string(exe);
            for (const auto& arg : child_args)
            {
                child_command.args.emplace_back(arg);
            }
            const auto spawned = Platform::spawn_daemon(child_command, stdout_log, header);
            if (!spawned)
            {
                err << label << ": could not start the detached " << what << ": " << spawned.error() << std::endl;
                return std::nullopt;
            }
            return LaunchedChild{static_cast<unsigned long>(spawned->pid), nullptr, spawned->start_token};
        }

        [[nodiscard]] bool launched_child_gone(const LaunchedChild& child)
        {
            // A token of 0 means the child was already gone when the spawn read it.
            return child.start_token == 0 || !Platform::is_same_process_alive(static_cast<long long>(child.pid), child.start_token);
        }

        // The Windows detach_daemon's flow (already-running checks, launch, wait for /api/status) without a process
        // handle: the launcher is not the daemon's parent, so "it exited" is the identity going away, and "it lost a
        // concurrent start" is the singleton being held by someone else at that moment.
        [[nodiscard]] DetachResult detach_daemon(int port, const std::vector<std::string>& child_args, std::ostream& out, std::ostream& err)
        {
            DetachResult result;
            auto record_path = daemon_record_path();
            const std::string host = probe_host();
            const auto already_running = [&](const char* evidence, std::optional<std::uint32_t> pid) {
                out << (brand_command("--detach") + ": already running (pid ") << (pid ? std::to_string(*pid) : std::string("unknown")) << ") on port "
                    << port << " -- " << evidence << ("; nothing started.\n  stop it with:          " + brand_command("--stop") + " --port ") << port
                    << std::endl;
                result.exit_code = 0;
                result.pid = pid;
                result.already_running = true;
                return result;
            };
            const auto owner_pid = [&]() -> std::optional<std::uint32_t> {
                if (const auto probe = probe_version(host, port, 2); probe.pid)
                {
                    return probe.pid;
                }
                if (const auto holder = singleton_holder(http_daemon_target(port)); holder && holder->pid != 0)
                {
                    return holder->pid;
                }
                return port_owner_pid(port, self_pid());
            };
            if (const auto existing = read_daemon_record(record_path); existing && existing->port == port && record_process_is_live(*existing))
            {
                return already_running("daemon-process.json names a live daemon on this port", existing->pid);
            }
            if (singleton_held_elsewhere(port))
            {
                return already_running("another process holds the port singleton", owner_pid());
            }
            if (const auto probe = probe_version(host, port, 2); probe.answered)
            {
                return already_running(
                    "a Kaarne daemon answers /api/version on this port", probe.pid ? probe.pid : port_owner_pid(port, self_pid()));
            }

            record_path = daemon_record_path();

            const auto stdout_log = daemon_stdout_log_path();
            prepare_stdout_log(stdout_log);
            const std::uintmax_t stdout_offset = file_size_or_zero(stdout_log);
            const std::filesystem::path server_log = path_from_utf8(shared_server_log_path());
            const std::uintmax_t server_offset = file_size_or_zero(server_log);

            const std::string header = "[" + utc_stamp("%Y-%m-%d %H:%M:%SZ") + "] " + brand_command("--detach") + " (parent pid " + std::to_string(self_pid())
                + ") launching the detached daemon for port " + std::to_string(port) + "\n";
            const auto launched = launch_detached_child(child_args, stdout_log, header, brand_command("--detach"), "daemon", err);
            if (!launched)
            {
                return result;
            }
            const auto child_pid = static_cast<std::uint32_t>(launched->pid);
            const auto lock_text = [&]() -> std::string {
                const auto lock = singleton_lock_path(http_daemon_target(port));
                return lock ? utf8_string(*lock) : "unavailable (" + lock.error() + ")";
            };

            const auto deadline = std::chrono::steady_clock::now() + kDetachReadyBudget;
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (launched_child_gone(*launched))
                {
                    if (singleton_held_elsewhere(port))
                    {
                        return already_running("this launch lost the port singleton to a concurrent start", owner_pid());
                    }
                    err << (brand_command("--detach") + ": the daemon (pid ") << child_pid << ") exited before it served /api/status (its exit code is "
                        << "not readable here: it is not this process's child)\n";
                    print_tail(err, "daemon stdout/stderr", stdout_log, stdout_offset);
                    print_tail(err, "server.log", server_log, server_offset);
                    err << std::flush;
                    return result;
                }
                auto record = read_daemon_record(record_path);
                bool record_names_child = record && record->pid == child_pid && record->port == port;
                const bool child_answers = !record_names_child && [&] {
                    const auto probe = probe_version(host, port, 2);
                    return probe.answered && probe.pid == std::optional<std::uint32_t>(child_pid);
                }();
                if (child_answers)
                {
                    for (int i = 0; i < 20 && !record_names_child; ++i)
                    {
                        sleep_ms(100);
                        record = read_daemon_record(record_path);
                        record_names_child = record && record->pid == child_pid && record->port == port;
                    }
                }
                if (record_names_child || child_answers)
                {
                    httplib::Client client(host, port);
                    client.set_connection_timeout(2);
                    client.set_read_timeout(5);
                    if (auto res = client.Get("/api/status"))
                    {
                        result.exit_code = 0;
                        result.pid = child_pid;
                        result.server_log = record_names_child ? record->server_log : std::string();
                        out << "Kaarne daemon detached: pid=" << child_pid << " port=" << port << " (http://" << host << ":" << port
                            << "/api/status answered HTTP " << res->status << ")\n"
                            << "  server.log:            "
                            << (result.server_log.empty() ? std::string("unknown (no record names this daemon)") : result.server_log) << "\n"
                            << "  stdout/stderr:         " << utf8_string(stdout_log) << "\n"
                            << "  record:                "
                            << (record_names_child ? utf8_string(record_path) : std::string("not written (another daemon's record is live)"))
                            << "\n"
                            << "  singleton:             " << lock_text() << "\n"
                            << ("  stop it with:          " + brand_command("--stop") + " --port ") << port << std::endl;
                        return result;
                    }
                }
                sleep_ms(250);
            }
            err << (brand_command("--detach") + ": the daemon (pid ") << child_pid << ") did not serve /api/status within "
                << std::chrono::duration_cast<std::chrono::seconds>(kDetachReadyBudget).count()
                << (" s. It is still running and was NOT stopped -- check the logs below, then `" + brand_command("--stop") + " --port ") << port
                << "` if it should not be up.\n";
            print_tail(err, "daemon stdout/stderr", stdout_log, stdout_offset);
            print_tail(err, "server.log", server_log, server_offset);
            err << std::flush;
            result.pid = child_pid;
            return result;
        }

        // One process a POSIX stop signals: named by (pid, start token) BEFORE anything is sent.
        struct SignalTarget
        {
            std::uint32_t pid = 0;
            std::uint64_t start_token = 0;
            bool gone = false;
        };

        [[nodiscard]] std::vector<std::uint32_t> signal_target_pids(const std::vector<SignalTarget>& targets)
        {
            std::vector<std::uint32_t> pids;
            for (const auto& target : targets)
            {
                pids.push_back(target.pid);
            }
            return pids;
        }

        // The singleton holder (when its identity is readable and live) plus the record's process (when it names a
        // live process and `record_matches` says it is this target's), deduplicated. Never anything found by name.
        [[nodiscard]] std::vector<SignalTarget> collect_signal_targets(
            const std::optional<SingletonHolder>& holder, const std::optional<DaemonRecord>& record, bool record_matches)
        {
            std::vector<SignalTarget> targets;
            if (holder && holder->pid != 0 && holder->start_token != 0 && holder->pid != self_pid()
                && Platform::is_same_process_alive(static_cast<long long>(holder->pid), holder->start_token))
            {
                targets.push_back({holder->pid, holder->start_token, false});
            }
            if (record && record_matches && record->pid != self_pid() && record_process_is_live(*record)
                && std::none_of(targets.begin(), targets.end(), [&](const SignalTarget& t) { return t.pid == record->pid; }))
            {
                targets.push_back({record->pid, record->creation_time, false});
            }
            return targets;
        }

        // SIGTERM to every target through Platform::signal_process (the identity is re-proven on the object being
        // signalled). Returns "" when every target either got it or is already gone, else what failed.
        [[nodiscard]] std::string send_sigterm(std::vector<SignalTarget>& targets)
        {
            std::string failures;
            for (auto& target : targets)
            {
                switch (Platform::signal_process(static_cast<long long>(target.pid), target.start_token, Platform::StopSignal::terminate))
                {
                case Platform::SignalOutcome::delivered:
                    break;
                case Platform::SignalOutcome::gone:
                case Platform::SignalOutcome::mismatch: // the named process ended (its pid may be reused): never signalled
                    target.gone = true;
                    break;
                case Platform::SignalOutcome::denied:
                    failures += (failures.empty() ? "" : ", ") + std::string("pid ") + std::to_string(target.pid) + " denied";
                    break;
                case Platform::SignalOutcome::failed:
                    failures += (failures.empty() ? "" : ", ") + std::string("pid ") + std::to_string(target.pid) + " failed";
                    break;
                }
            }
            return failures;
        }

        // Waits (one shared budget) until every target is gone. Returns the pids still running.
        [[nodiscard]] std::vector<std::uint32_t> wait_targets_gone(std::vector<SignalTarget>& targets, std::chrono::milliseconds budget)
        {
            const auto deadline = std::chrono::steady_clock::now() + budget;
            std::vector<std::uint32_t> still_running;
            for (auto& target : targets)
            {
                if (target.gone)
                {
                    continue;
                }
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
                target.gone = Platform::wait_process_gone(
                    static_cast<long long>(target.pid), target.start_token, left.count() > 0 ? left : std::chrono::milliseconds(0));
                if (!target.gone)
                {
                    still_running.push_back(target.pid);
                }
            }
            return still_running;
        }
#endif
    } // namespace

    std::vector<std::string> detached_child_args(const std::vector<std::string>& args)
    {
        std::vector<std::string> out;
        out.reserve(args.size() + 1);
        out.emplace_back(kDetachedChildFlag);
        for (const auto& arg : args)
        {
            if (arg != kDetachFlag)
            {
                out.push_back(arg);
            }
        }
        return out;
    }

    std::wstring quote_windows_arg(const std::wstring& arg)
    {
        if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
        {
            return arg;
        }
        std::wstring quoted = L"\"";
        for (auto it = arg.begin();; ++it)
        {
            std::size_t backslashes = 0;
            while (it != arg.end() && *it == L'\\')
            {
                ++it;
                ++backslashes;
            }
            if (it == arg.end())
            {
                // Doubled: they precede the closing quote.
                quoted.append(backslashes * 2, L'\\');
                break;
            }
            if (*it == L'"')
            {
                quoted.append(backslashes * 2 + 1, L'\\');
                quoted.push_back(L'"');
            }
            else
            {
                quoted.append(backslashes, L'\\');
                quoted.push_back(*it);
            }
        }
        quoted.push_back(L'"');
        return quoted;
    }

    std::wstring stop_event_name(int port)
    {
        return stop_event_name(http_daemon_target(port));
    }

    std::string stop_channel_name(int port)
    {
        // The Windows text is exactly the one main.cpp's on_bound built before (stop_event_name, narrowed).
        if constexpr (std::string_view(Platform::platform_name()) == std::string_view("windows"))
        {
            return "Local\\Kaarne-daemon-stop-" + std::to_string(port);
        }
        else
        {
            return "SIGTERM";
        }
    }

    std::optional<int> parse_port_option(const std::vector<std::string>& rest, std::string& error)
    {
        error.clear();
        if (rest.empty())
        {
            return std::nullopt;
        }
        if (rest[0] != "--port")
        {
            error = "unexpected argument \"" + rest[0] + "\" (only --port N is accepted)";
            return std::nullopt;
        }
        if (rest.size() < 2)
        {
            error = "--port needs a port number";
            return std::nullopt;
        }
        if (rest.size() > 2)
        {
            error = "unexpected argument \"" + rest[2] + "\" after --port " + rest[1];
            return std::nullopt;
        }
        auto port = parse_port_text(rest[1]);
        if (!port)
        {
            error = "\"" + rest[1] + "\" is not a valid port number (1-65535)";
        }
        return port;
    }

    std::optional<int> port_from_env()
    {
        const auto value = brand_env("HTTP_PORT");
        return value ? parse_port_text(*value) : std::nullopt;
    }

    bool adopt_port_env(int port)
    {
        if (port_from_env() == std::optional<int>(port))
        {
            return false;
        }
        return Platform::set_process_env(brand_env_new_name("HTTP_PORT"), std::to_string(port));
    }

    // ---- stop authority + stop ticket ----

    StopOptions parse_stop_options(const std::vector<std::string>& rest, std::string& error)
    {
        error.clear();
        StopOptions options;
        for (std::size_t i = 0; i < rest.size(); ++i)
        {
            const std::string& token = rest[i];
            if (token == kForceFlag)
            {
                options.force = true;
                continue;
            }
            if (token != "--port")
            {
                error = "unexpected argument \"" + token + "\" (accepted: --port N, --force)";
                return {};
            }
            if (i + 1 >= rest.size())
            {
                error = "--port needs a port number";
                return {};
            }
            const std::string& value = rest[++i];
            options.port = parse_port_text(value);
            if (!options.port)
            {
                error = "\"" + value + "\" is not a valid port number (1-65535)";
                return {};
            }
        }
        return options;
    }

    // The file halves of write_stop_ticket / consume_stop_ticket,
    // shared by the port and the ControlTarget overloads.
    [[nodiscard]] bool write_ticket_file(const std::filesystem::path& home, const std::filesystem::path& path, const StopTicket& ticket);
    [[nodiscard]] TicketCheck consume_ticket_file(
        const std::filesystem::path& path, const std::filesystem::path& home, int port, long long now_ms, std::string& detail);

    std::filesystem::path stop_ticket_path(const std::filesystem::path& home, int port)
    {
        return home / ("daemon-stop-ticket-" + std::to_string(port) + ".json");
    }

    bool write_stop_ticket(const std::filesystem::path& home, const StopTicket& ticket)
    {
        return write_ticket_file(home, stop_ticket_path(home, ticket.port), ticket);
    }

    bool write_ticket_file(const std::filesystem::path& home, const std::filesystem::path& path, const StopTicket& ticket)
    {
        std::error_code ec;
        std::filesystem::create_directories(home, ec);
        auto tmp = path;
        tmp += "." + std::to_string(ticket.by_pid) + ".tmp";
        const auto at_seconds = static_cast<std::time_t>(ticket.at_ms / 1000);
        std::tm utc{};
        char stamp[32] = "";
        if (Platform::utc_tm(at_seconds, utc))
        {
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
        }
        const nlohmann::json json{
            {"port", ticket.port}, {"byPid", ticket.by_pid}, {"at", ticket.at_ms}, {"atUtc", stamp}, {"forced", ticket.forced}};
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                return false;
            }
            out << json.dump() << "\n";
            if (!out)
            {
                return false;
            }
        }
        // Replaces an existing ticket (MSVC's rename is MoveFileExW with MOVEFILE_REPLACE_EXISTING).
        std::filesystem::rename(tmp, path, ec);
        if (ec)
        {
            std::filesystem::remove(tmp, ec);
            return false;
        }
        return true;
    }

    TicketCheck consume_stop_ticket(const std::filesystem::path& home, int port, long long now_ms, std::string& detail)
    {
        return consume_ticket_file(stop_ticket_path(home, port), home, port, now_ms, detail);
    }

    TicketCheck consume_ticket_file(
        const std::filesystem::path& path, const std::filesystem::path& home, int port, long long now_ms, std::string& detail)
    {
        const std::string where = " in " + utf8_string(home);
        std::string text;
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                detail = "no stop ticket" + where;
                return TicketCheck::missing;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            text = buffer.str();
        }
        // Good for one stop, whatever it says.
        std::error_code ec;
        std::filesystem::remove(path, ec);
        const auto json = nlohmann::json::parse(text, nullptr, false);
        const auto at = json.is_object() ? json.find("at") : json.end();
        const auto ticket_port = json.is_object() ? json.find("port") : json.end();
        if (!json.is_object() || at == json.end() || !at->is_number_integer() || ticket_port == json.end() || !ticket_port->is_number_integer()
            || ticket_port->get<int>() != port)
        {
            detail = "unreadable stop ticket" + where + " (not a ticket for port " + std::to_string(port) + ")";
            return TicketCheck::malformed;
        }
        const long long age_ms = now_ms - at->get<long long>();
        if (age_ms > kStopTicketMaxAgeMs || -age_ms > kStopTicketMaxFutureMs)
        {
            detail = "stale stop ticket" + where + " (age " + std::to_string(age_ms) + "ms, limit " + std::to_string(kStopTicketMaxAgeMs) + "ms)";
            return TicketCheck::stale;
        }
        const auto by = json.find("byPid");
        const auto forced = json.find("forced");
        detail = "stop ticket" + where + " byPid=" + (by != json.end() && by->is_number_unsigned() ? std::to_string(by->get<std::uint32_t>()) : std::string("unknown"))
            + " age=" + std::to_string(age_ms) + "ms" + (forced != json.end() && forced->is_boolean() && forced->get<bool>() ? " forced=true" : "");
        return TicketCheck::accepted;
    }

    long long system_now_ms()
    {
        return static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    }

    std::string daemon_home_mapping_name(int port)
    {
        return "Kaarne-daemon-home-" + std::to_string(port);
    }

    std::optional<std::filesystem::path> published_daemon_home(int port)
    {
        const auto text = Platform::read_named_text(daemon_home_mapping_name(port));
        if (!text || text->empty())
        {
            // off Windows the port's singleton lock records the home (singleton_holder). On
            // Windows singleton_holder is always nullopt, so this is the unchanged "none".
            if (const auto holder = singleton_holder(http_daemon_target(port)); holder && !holder->home.empty())
            {
                return holder->home;
            }
            return std::nullopt;
        }
        return path_from_utf8(*text);
    }

    bool same_home(const std::filesystem::path& a, const std::filesystem::path& b)
    {
        // This OS's path rule: Windows case-insensitive, POSIX byte-exact.
        return !a.empty() && !b.empty() && Platform::same_image_path(normal_home_text(a), normal_home_text(b));
    }

    std::filesystem::path daemon_record_path()
    {
        return Orchestrator::kaarne_home_dir() / "daemon-process.json";
    }

    std::filesystem::path daemon_stdout_log_path()
    {
        return Orchestrator::kaarne_home_dir() / "daemon-stdout.log";
    }

    std::optional<DaemonRecord> read_daemon_record(const std::filesystem::path& path)
    {
        std::ifstream in(path, std::ios::binary);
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
        const auto port = json.find("port");
        const auto created = json.find("creationTime");
        if (pid == json.end() || !pid->is_number_unsigned() || port == json.end() || !port->is_number_integer() || created == json.end()
            || !created->is_number_unsigned())
        {
            return std::nullopt;
        }
        DaemonRecord record;
        record.pid = pid->get<std::uint32_t>();
        record.port = port->get<int>();
        record.creation_time = created->get<std::uint64_t>();
        const auto text = [&](const char* key) {
            const auto it = json.find(key);
            return it != json.end() && it->is_string() ? it->get<std::string>() : std::string{};
        };
        record.bind = text("bind");
        record.exe = text("exe");
        record.server_log = text("serverLog");
        record.stdout_log = text("stdoutLog");
        record.started_at = text("startedAt");
        const auto detached = json.find("detached");
        record.detached = detached != json.end() && detached->is_boolean() && detached->get<bool>();
        // absent in records written by older builds.
        if (const auto env = json.find("launchEnv"); env != json.end() && env->is_object())
        {
            record.has_launch_context = true;
            record.cwd = text("cwd");
            for (const auto& [name, value] : env->items())
            {
                if (value.is_string() && !is_secret_env_name(name))
                {
                    record.launch_env.emplace_back(name, value.get<std::string>());
                }
            }
        }
        return record;
    }

    const std::vector<std::string>& launch_env_names()
    {
        static const std::vector<std::string> names{
            "KAARNE_PROJECT_ROOT",
            "KAARNE_REPO_ROOT",
            "KAARNE_WEB_ROOT",
            "KAARNE_HTTP_BIND",
            "KAARNE_HTTP_PORT",
            "KAARNE_LAN_SCOPE",
            "KAARNE_HOME",
            "KAARNE_BUILD_ROOT",
            "KAARNE_CACHE_ROOT",
            "KAARNE_WORKTREES_ROOT",
            "KAARNE_QUICK_CHAT_ROOT",
            "KAARNE_ATTACHMENTS_ROOT",
            "KAARNE_DEFAULT_WORKSPACE",
            "KAARNE_GATE_LOCK_DIR",
            "KAARNE_DAEMON_CONTROL_LOG",
        };
        return names;
    }

    bool is_secret_env_name(const std::string& name)
    {
        std::string upper = name;
        std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        for (const char* word : {"TOKEN", "PASSWORD", "PASSWD", "SECRET", "KEY", "DSN", "CREDENTIAL"})
        {
            if (upper.find(word) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    std::optional<std::string> launch_env_value(const DaemonRecord& record, const std::string& name)
    {
        const std::string spelling = brand_env_new_name(name); // a record's old-spelled entry is not read
        for (const auto& [key, value] : record.launch_env)
        {
            if (key == spelling)
            {
                return value;
            }
        }
        return std::nullopt;
    }

    void replay_launch_env(const DaemonRecord& record)
    {
        std::vector<std::pair<std::string, std::string>> recorded;
        for (const auto& name : launch_env_names())
        {
            (void)Platform::unset_process_env(name);
            if (const auto value = launch_env_value(record, name); value && !is_secret_env_name(name))
            {
                recorded.emplace_back(name, *value);
            }
        }
        Platform::set_environment_utf8(recorded);
    }

    void capture_launch_context(DaemonRecord& record)
    {
        record.has_launch_context = true;
        std::error_code ec;
        const auto cwd = std::filesystem::current_path(ec);
        record.cwd = ec ? std::string() : utf8_string(cwd);
        record.launch_env.clear();
        for (const auto& name : launch_env_names())
        {
            if (is_secret_env_name(name))
            {
                continue;
            }
            if (const auto value = getenv_string(name.c_str()))
            {
                record.launch_env.emplace_back(name, *value);
            }
        }
    }

    bool write_daemon_record(const std::filesystem::path& path, const DaemonRecord& record)
    {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        nlohmann::json json{
            {"pid", record.pid},
            {"port", record.port},
            {"creationTime", record.creation_time},
            {"bind", record.bind},
            {"exe", record.exe},
            {"serverLog", record.server_log},
            {"stdoutLog", record.stdout_log},
            {"detached", record.detached},
            {"startedAt", record.started_at},
        };
        if (record.has_launch_context)
        {
            json["cwd"] = record.cwd;
            nlohmann::json env = nlohmann::json::object();
            for (const auto& [name, value] : record.launch_env)
            {
                if (!is_secret_env_name(name))
                {
                    env[name] = value;
                }
            }
            json["launchEnv"] = std::move(env);
        }
        auto tmp = path;
        tmp += "." + std::to_string(record.pid) + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                return false;
            }
            out << json.dump(2) << "\n";
            if (!out)
            {
                return false;
            }
        }
#ifdef _WIN32
        if (!MoveFileExW(tmp.wstring().c_str(), path.wstring().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            std::filesystem::remove(tmp, ec);
            return false;
        }
#else
        std::filesystem::rename(tmp, path, ec);
        if (ec)
        {
            std::filesystem::remove(tmp, ec);
            return false;
        }
#endif
        return true;
    }

    bool remove_daemon_record_if_owned(const std::filesystem::path& path, std::uint32_t pid, std::uint64_t creation_time)
    {
        const auto record = read_daemon_record(path);
        if (!record || record->pid != pid || record->creation_time != creation_time)
        {
            return false;
        }
        std::error_code ec;
        return std::filesystem::remove(path, ec);
    }

    // Both on Platform::ProcessTable. Same rule as open_record_process: the pid is
    // running AND its start token equals the recorded one (Windows: the creation FILETIME, as before; POSIX: the
    // /proc start token, so a POSIX daemon record now carries a real identity instead of 0).
    bool record_process_is_live(const DaemonRecord& record)
    {
        if (record.pid == 0 || record.creation_time == 0)
        {
            return false;
        }
        return Platform::is_same_process_alive(static_cast<long long>(record.pid), record.creation_time);
    }

    std::uint64_t current_process_creation_time()
    {
        return Platform::current_start_token();
    }

    std::wstring singleton_mutex_name(int port)
    {
        return singleton_mutex_name(http_daemon_target(port));
    }

    PortSingleton::~PortSingleton()
    {
        release();
    }

    PortSingleton::State PortSingleton::acquire(int port, std::string& error)
    {
        return acquire(http_daemon_target(port), error);
    }

    PortSingleton::State PortSingleton::acquire(const ControlTarget& target, std::string& error)
    {
        error.clear();
#ifdef _WIN32
        if (owned_)
        {
            return State::acquired;
        }
        if (mutex_ == nullptr)
        {
            const std::wstring name = singleton_mutex_name(target);
            // bInitialOwner FALSE on purpose: ownership comes from the wait
            // below, the same way for "created it" and "opened it".
            HANDLE mutex = CreateMutexW(nullptr, FALSE, name.c_str());
            if (mutex == nullptr)
            {
                error = "CreateMutexW failed error=" + std::to_string(GetLastError());
                return State::error;
            }
            mutex_ = mutex;
        }
        switch (WaitForSingleObject(static_cast<HANDLE>(mutex_), 0))
        {
        case WAIT_OBJECT_0:
        case WAIT_ABANDONED: // a predecessor died holding it -- ours now
            owned_ = true;
            return State::acquired;
        case WAIT_TIMEOUT:
            return State::held_elsewhere;
        default:
            error = "WaitForSingleObject failed error=" + std::to_string(GetLastError());
            return State::error;
        }
#else
        // The flock'd lock file, holding this process's identity and KAARNE_HOME.
        if (owned_)
        {
            return State::acquired;
        }
        const auto path = singleton_lock_path(target);
        if (!path)
        {
            error = path.error();
            return State::error;
        }
        const std::string identity = singleton_identity_text(
            target, static_cast<std::uint32_t>(Platform::current_pid()), current_process_creation_time(), Orchestrator::kaarne_home_dir());
        switch (lock_.acquire(*path, identity, error))
        {
        case Platform::InstanceLock::State::acquired:
            owned_ = true;
            return State::acquired;
        case Platform::InstanceLock::State::held_elsewhere:
            return State::held_elsewhere;
        case Platform::InstanceLock::State::error:
            break;
        }
        return State::error;
#endif
    }

    void PortSingleton::release()
    {
#ifdef _WIN32
        if (owned_)
        {
            ReleaseMutex(static_cast<HANDLE>(mutex_));
            owned_ = false;
        }
        if (mutex_ != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(mutex_));
            mutex_ = nullptr;
        }
#else
        lock_.release();
        owned_ = false;
#endif
    }

    bool singleton_held_elsewhere(int port)
    {
        return singleton_held_elsewhere(http_daemon_target(port));
    }

    bool singleton_held_elsewhere(const ControlTarget& target)
    {
#ifdef _WIN32
        // OpenMutexW, not CreateMutexW: a probe must never be the one that
        // brings the name into existence.
        const std::wstring name = singleton_mutex_name(target);
        HANDLE mutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, name.c_str());
        if (mutex == nullptr)
        {
            return false;
        }
        const DWORD wait = WaitForSingleObject(mutex, 0);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED)
        {
            ReleaseMutex(mutex);
        }
        CloseHandle(mutex);
        return wait == WAIT_TIMEOUT;
#else
        // Read-only (Platform::probe_instance_lock never creates the file nor keeps a lock).
        const auto path = singleton_lock_path(target);
        return path && Platform::probe_instance_lock(*path).held;
#endif
    }

    std::expected<std::filesystem::path, std::string> singleton_lock_path(const ControlTarget& target)
    {
        auto dir = Platform::instance_lock_dir();
        if (!dir)
        {
            return std::unexpected(dir.error());
        }
        return *dir / ((target.kind == ProcessKind::http_daemon ? "daemon-" : "model-host-") + target.key + ".lock");
    }

    std::string singleton_identity_text(
        const ControlTarget& target, std::uint32_t pid, std::uint64_t start_token, const std::filesystem::path& home)
    {
        const nlohmann::json json{
            {"pid", pid},
            {"startToken", start_token},
            {"home", utf8_string(home)},
            {"kind", target.kind == ProcessKind::http_daemon ? "http_daemon" : "model_host"},
            {"key", target.key},
        };
        return json.dump() + "\n";
    }

    std::optional<SingletonHolder> parse_singleton_identity(const std::string& text)
    {
        SingletonHolder holder;
        const auto json = nlohmann::json::parse(text, nullptr, false);
        if (json.is_discarded() || !json.is_object())
        {
            return holder; // held, identity not readable (yet)
        }
        if (const auto pid = json.find("pid"); pid != json.end() && pid->is_number_unsigned())
        {
            holder.pid = pid->get<std::uint32_t>();
        }
        if (const auto token = json.find("startToken"); token != json.end() && token->is_number_unsigned())
        {
            holder.start_token = token->get<std::uint64_t>();
        }
        if (const auto home = json.find("home"); home != json.end() && home->is_string())
        {
            holder.home = path_from_utf8(home->get<std::string>());
        }
        return holder;
    }

    std::optional<SingletonHolder> singleton_holder(const ControlTarget& target)
    {
        const auto path = singleton_lock_path(target);
        if (!path)
        {
            return std::nullopt;
        }
        const auto probe = Platform::probe_instance_lock(*path);
        if (!probe.held)
        {
            return std::nullopt;
        }
        return parse_singleton_identity(probe.identity);
    }

    std::vector<std::uint32_t> listening_pids(int port)
    {
        std::set<std::uint32_t> pids;
#ifdef _WIN32
        const auto collect = [&](ULONG family) {
            std::vector<std::byte> buffer(16 * 1024);
            for (int attempt = 0; attempt < 4; ++attempt)
            {
                DWORD size = static_cast<DWORD>(buffer.size());
                const DWORD rc = GetExtendedTcpTable(buffer.data(), &size, FALSE, family, TCP_TABLE_OWNER_PID_LISTENER, 0);
                if (rc == ERROR_INSUFFICIENT_BUFFER)
                {
                    buffer.resize(static_cast<std::size_t>(size) + 4096);
                    continue;
                }
                if (rc != NO_ERROR)
                {
                    return;
                }
                if (family == AF_INET)
                {
                    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buffer.data());
                    for (DWORD i = 0; i < table->dwNumEntries; ++i)
                    {
                        const auto& row = table->table[i];
                        if (row.dwState == static_cast<DWORD>(MIB_TCP_STATE_LISTEN) && ntohs(static_cast<u_short>(row.dwLocalPort)) == port)
                        {
                            pids.insert(row.dwOwningPid);
                        }
                    }
                }
                else
                {
                    const auto* table = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(buffer.data());
                    for (DWORD i = 0; i < table->dwNumEntries; ++i)
                    {
                        const auto& row = table->table[i];
                        if (row.dwState == static_cast<DWORD>(MIB_TCP_STATE_LISTEN) && ntohs(static_cast<u_short>(row.dwLocalPort)) == port)
                        {
                            pids.insert(row.dwOwningPid);
                        }
                    }
                }
                return;
            }
        };
        collect(AF_INET);
        collect(AF_INET6);
#else
        (void)port;
#endif
        return {pids.begin(), pids.end()};
    }

    std::optional<std::uint32_t> port_owner_pid(int port, std::uint32_t exclude_pid)
    {
        if (const auto record = read_daemon_record(daemon_record_path());
            record && record->port == port && record->pid != exclude_pid && record_process_is_live(*record))
        {
            return record->pid;
        }
        for (const auto pid : listening_pids(port))
        {
            if (pid != exclude_pid && pid != 0)
            {
                return pid;
            }
        }
        // off Windows the port's singleton lock names its owner (always nullopt on Windows).
        if (const auto holder = singleton_holder(http_daemon_target(port)); holder && holder->pid != 0 && holder->pid != exclude_pid)
        {
            return holder->pid;
        }
        return std::nullopt;
    }

    std::string singleton_exit_line(int port, std::optional<std::uint32_t> owner_pid)
    {
        return "daemon-singleton: another daemon owns port " + std::to_string(port) + " (pid "
            + (owner_pid ? std::to_string(*owner_pid) : std::string("unknown")) + ") — exiting";
    }

    VersionProbe probe_version(const std::string& host, int port, int timeout_seconds)
    {
        VersionProbe probe;
        httplib::Client client(host, port);
        client.set_connection_timeout(timeout_seconds);
        client.set_read_timeout(timeout_seconds);
        client.set_keep_alive(false);
        const auto res = client.Get("/api/version");
        if (!res || res->status != 200)
        {
            return probe;
        }
        const auto json = nlohmann::json::parse(res->body, nullptr, false);
        // A Kaarne daemon answers with "version", the only key read here.
        if (json.is_discarded() || !json.is_object() || !json.contains("version"))
        {
            return probe;
        }
        probe.answered = true;
        if (const auto pid = json.find("pid"); pid != json.end() && pid->is_number_unsigned())
        {
            probe.pid = pid->get<std::uint32_t>();
        }
        return probe;
    }

    IdentitySelfCheck identity_self_check(
        const std::string& host, int port, std::uint32_t own_pid, int probes, const std::function<bool()>& should_stop)
    {
        IdentitySelfCheck result;
        std::set<std::uint32_t> foreign;
        for (int i = 0; i < probes; ++i)
        {
            if (should_stop && should_stop())
            {
                break;
            }
            ++result.probes;
            const auto probe = probe_version(host, port, 3);
            if (!probe.answered)
            {
                continue;
            }
            ++result.answered;
            if (probe.pid && *probe.pid == own_pid)
            {
                ++result.own;
            }
            else if (probe.pid)
            {
                foreign.insert(*probe.pid);
            }
            else
            {
                // This build always sends a pid, so an answer without one
                // came from an older build: another process by definition.
                ++result.foreign_without_pid;
            }
        }
        result.foreign_pids.assign(foreign.begin(), foreign.end());
        return result;
    }

    std::string identity_self_check_line(const IdentitySelfCheck& result, const std::string& bind, std::uint32_t own_pid)
    {
        const std::string counts = " probes=" + std::to_string(result.probes) + " answered=" + std::to_string(result.answered)
            + " own=" + std::to_string(result.own);
        if (!result.foreign_pids.empty() || result.foreign_without_pid > 0)
        {
            return "daemon-identity self-check MISMATCH pid=" + std::to_string(own_pid) + " bind=" + bind + " foreign_pids="
                + (result.foreign_pids.empty() ? std::string("unknown") : pid_list(result.foreign_pids))
                + " foreign_without_pid=" + std::to_string(result.foreign_without_pid) + counts
                + " -- another process also answers on this port: requests are split between processes, and a daemon-proxy token "
                  "this daemon minted is rejected by the other one (401 daemon_proxy_token_mismatch, not an ordinary invalid "
                  "token). Stop the extra daemon; only one launcher should start Kaarne";
        }
        return "daemon-identity self-check " + std::string(result.answered > 0 ? "ok" : "inconclusive") + " pid=" + std::to_string(own_pid)
            + " bind=" + bind + counts;
    }

    StopCommandListener::~StopCommandListener()
    {
        stop();
#ifdef _WIN32
        // Held until here on purpose: while this handle is open the named
        // event exists, and a pid-less `kaarne --stop` reads the event
        // disappearing as "the daemon is gone".
        if (stop_event_ != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(stop_event_));
            stop_event_ = nullptr;
        }
#endif
    }

    std::string StopCommandListener::start(
        int port, std::function<void()> on_stop_command, std::string& note, std::function<void(const std::string&)> on_ignored)
    {
        return start(http_daemon_target(port), Orchestrator::kaarne_home_dir(), std::move(on_stop_command), note, std::move(on_ignored));
    }

    std::string StopCommandListener::start(const ControlTarget& target, const std::filesystem::path& home, std::function<void()> on_stop_command,
        std::string& note, std::function<void(const std::string&)> on_ignored)
    {
        note.clear();
#ifdef _WIN32
        if (waiter_.joinable())
        {
            return "already started";
        }
        const bool http = target.kind == ProcessKind::http_daemon;
        const std::wstring name = stop_event_name(target);
        HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, name.c_str());
        if (stop_event == nullptr)
        {
            return "CreateEventW failed error=" + std::to_string(GetLastError());
        }
        if (GetLastError() == ERROR_ALREADY_EXISTS)
        {
            // Someone still holds an event of this name: a `kaarne --stop`
            // probe handle, or a predecessor's handle that outlived it.
            // start() only runs in
            // the daemon that OWNS the port singleton (main.cpp takes it
            // before anything else), so this can no longer be a second live
            // daemon resetting the running one's event.
            // Neither of those leftovers' stop requests is ours.
            ResetEvent(stop_event);
            note = "event-already-existed-reset (stale handle; this process owns the port singleton)";
        }
        HANDLE quit_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (quit_event == nullptr)
        {
            const DWORD error = GetLastError();
            CloseHandle(stop_event);
            return "CreateEventW(quit) failed error=" + std::to_string(error);
        }
        stop_event_ = stop_event;
        quit_event_ = quit_event;

        // Publish whose daemon this is
        // (--stop's authority check, --force's ticket home). Best effort: a
        // daemon that cannot publish is still stoppable from a home whose
        // daemon-process.json names it. http only -- a model
        // host's names are derived from its home already.
        const int port = http ? std::stoi(target.key) : 0;
        if (http)
        {
            std::string publish_error;
            home_text_ = Platform::publish_named_text(daemon_home_mapping_name(port), utf8_string(home), publish_error);
            if (!home_text_)
            {
                note += std::string(note.empty() ? "" : "; ") + "home-unpublished (" + publish_error + ")";
            }
        }

        waiter_ = std::thread([stop_event, quit_event, target, port, http, home, control_log = daemon_control_log_path(),
                                  callback = std::move(on_stop_command), ignored = std::move(on_ignored)] {
            HANDLE handles[2] = {stop_event, quit_event};
            for (;;)
            {
                // Reset BEFORE reading the ticket: a legitimate --stop that
                // sets the event after the reset is seen on the next wait,
                // and one that set it before wrote its ticket before that.
                if (WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_OBJECT_0 || !ResetEvent(stop_event))
                {
                    return;
                }
                std::string detail;
                if (consume_stop_ticket(target, home, system_now_ms(), detail) == TicketCheck::accepted)
                {
                    if (callback)
                    {
                        callback();
                    }
                    return;
                }
                const std::string line = http ? "stop-event ignored: " + detail + " -- the daemon keeps running (port=" + std::to_string(port)
                        + " pid=" + std::to_string(self_pid()) + ")"
                                              : "stop-event ignored: " + detail + " -- the model host keeps running (home=" + utf8_string(home)
                        + " pid=" + std::to_string(self_pid()) + ")";
                StopLog(control_log, brand_command(http ? "daemon" : "model-host")).line(line);
                if (ignored)
                {
                    ignored(line);
                }
            }
        });
        return {};
#else
        // Nothing to wait on. `kaarne --stop` / `kaarne model-host stop` send SIGTERM to this
        // process after proving its identity (pid + start token, from the singleton lock or the record) and checking
        // the KAARNE_HOME the singleton lock records; the termination handler (Platform::Signals) turns it into
        // the same stop as everywhere else. The home is published by the singleton lock, not here.
        (void)target;
        (void)home;
        (void)on_stop_command;
        (void)on_ignored;
        note = "posix: stop = SIGTERM to this pid, identity-checked";
        return {};
#endif
    }

    void StopCommandListener::stop()
    {
#ifdef _WIN32
        if (quit_event_ != nullptr)
        {
            SetEvent(static_cast<HANDLE>(quit_event_));
        }
        if (waiter_.joinable())
        {
            waiter_.join();
        }
        if (quit_event_ != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(quit_event_));
            quit_event_ = nullptr;
        }
#endif
    }

    int run_detach(const std::vector<std::string>& args)
    {
        // One body on both OSes; detach_daemon is the Windows (CreateProcessW) or the POSIX
        // (Platform::spawn_daemon) arm of the anonymous namespace above.
        std::string error;
        const auto port_option = parse_port_option(rest_of(args), error);
        if (!error.empty())
        {
            std::cerr << (brand_command("--detach") + ": ") << error << ("\nusage: " + brand_command("--detach") + " [--port N]") << std::endl;
            return kExitUsage;
        }
        const auto port = port_option ? port_option : port_from_env();
        if (!port)
        {
            std::cerr << (brand_command("--detach") + ": no port -- pass --port N or set KAARNE_HTTP_PORT (only the http daemon can run detached; the stdio "
                         "transport belongs to the client that spawned it)")
                      << std::endl;
            return kExitUsage;
        }
        return detach_daemon(*port, detached_child_args(args), std::cout, std::cerr).exit_code;
    }

    int run_stop(const std::vector<std::string>& args)
    {
#ifndef _WIN32
        // The POSIX arm. Same option parsing, authority check, daemon-control.log lines and exit
        // codes as the Windows arm below; the stop itself is a SIGTERM to the identity-proven (pid, start token) of
        // the port's singleton holder (and of the record's daemon on that port), never a bare pid, never a kill.
        std::string error;
        const StopOptions options = parse_stop_options(rest_of(args), error);
        if (!error.empty())
        {
            std::cerr << (brand_command("--stop") + ": ") << error << ("\nusage: " + brand_command("--stop") + " [--port N] [--force]") << std::endl;
            return kExitUsage;
        }
        const auto record_path = daemon_record_path();
        const auto record = read_daemon_record(record_path);
        std::optional<int> port = options.port ? options.port : port_from_env();
        if (!port && record)
        {
            port = record->port;
        }
        if (!port)
        {
            std::cerr << (brand_command("--stop") + ": no port -- pass --port N (no KAARNE_HTTP_PORT, no ") << utf8_string(record_path) << ")" << std::endl;
            return kExitUsage;
        }

        // Named BEFORE anything is sent; signal_process re-proves each identity on the object it signals.
        const auto holder = singleton_holder(http_daemon_target(*port));
        const bool record_matches = record && record->port == *port;
        std::vector<SignalTarget> targets = collect_signal_targets(holder, record, record_matches);
        const std::vector<std::uint32_t> target_pids = signal_target_pids(targets);
        const StopAuthority authority = stop_authority(*port, record);

        StopLog stop_log(daemon_control_log_path());
        {
            const ParentInfo parent = own_parent_info();
            stop_log.line("stop-requested port=" + std::to_string(*port) + " pid=" + std::to_string(self_pid())
                + " parent=" + std::to_string(parent.pid) + " parentImage=" + parent.image
                + " daemons=" + (target_pids.empty() ? std::string("none") : pid_list(target_pids))
                + " authority=" + (options.force && !authority.authorized ? std::string("forced") : authority.basis));
            std::cout << (brand_command("--stop") + ": this request is logged in ") << utf8_string(stop_log.path()) << std::endl;
        }
        const auto log_end = [&](const std::string& text) {
            stop_log.line(text + " port=" + std::to_string(*port) + " by=" + std::to_string(self_pid()));
        };

        if (targets.empty())
        {
            if (holder)
            {
                // Someone holds the port's singleton but its identity is not readable or not live (it is still
                // writing it, or the file was tampered with): nothing provable to signal.
                log_end("no-identity singleton=held");
                std::cerr << (brand_command("--stop") + ": the port ") << *port << " singleton is held, but its owner's identity (pid + start token) is not "
                          << "readable -- it has not finished starting. Not stopping it." << std::endl;
                return 1;
            }
            log_end("nothing-to-stop");
            std::cout << (brand_command("--stop") + ": no Kaarne daemon is running on port ") << *port << " (nothing to stop)" << std::endl;
            return kExitAlreadyRunningOrNothingToStop;
        }

        if (!authority.authorized && !options.force)
        {
            log_end("refused home=" + utf8_string(authority.own_home)
                + " daemonHome=" + (authority.daemon_home ? utf8_string(*authority.daemon_home) : std::string("unpublished"))
                + " daemons=" + pid_list(target_pids));
            std::cerr << refusal_text(brand_command("--stop"), *port, authority) << std::endl;
            return kExitRefused;
        }
        if (!authority.authorized)
        {
            log_end("forced daemonHome=" + (authority.daemon_home ? utf8_string(*authority.daemon_home) : std::string("unpublished")));
            std::cout << (brand_command("--stop") + ": --force -- the daemon on port ") << *port << " is not this KAARNE_HOME's (" << utf8_string(authority.own_home)
                      << "); stopping it anyway" << std::endl;
        }

        const auto matching = record_matches && std::any_of(targets.begin(), targets.end(), [&](const SignalTarget& t) { return t.pid == record->pid; })
            ? record
            : std::optional<DaemonRecord>{};
        const std::filesystem::path server_log =
            matching ? path_from_utf8(matching->server_log) : path_from_utf8(shared_server_log_path());
        const std::uintmax_t server_offset = server_log.empty() ? 0 : file_size_or_zero(server_log);
        const auto sent_at = std::chrono::steady_clock::now();
        if (const std::string failures = send_sigterm(targets); !failures.empty())
        {
            log_end("send-failed " + failures);
            std::cerr << (brand_command("--stop") + ": SIGTERM could not be sent (") << failures << ")" << std::endl;
            return 1;
        }
        std::cout << (brand_command("--stop") + ": SIGTERM sent to the daemon on port ") << *port << " (pid(s) " << pid_list(target_pids) << "), waiting up to "
                  << kStopExitBudget.count() / 1000 << " s for it to exit ..." << std::endl;

        const std::vector<std::uint32_t> still_running = wait_targets_gone(targets, kStopExitBudget);
        const auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - sent_at).count();
        if (!still_running.empty())
        {
            log_end("not-exited after=" + std::to_string(waited_ms) + "ms still-running=" + pid_list(still_running));
            std::cerr << (brand_command("--stop") + ": the daemon on port ") << *port << " did not exit within " << kStopExitBudget.count() / 1000
                      << " s (still running: pid(s) " << pid_list(still_running)
                      << "); it is still running and was NOT killed. Its server.log shows how far the shutdown got: " << utf8_string(server_log)
                      << std::endl;
            return 1;
        }
        // The exit code of a process that is not our child is not readable on POSIX.
        log_end("stopped pid=" + pid_list(target_pids) + " exitCode=unknown after=" + std::to_string(waited_ms) + "ms");
        for (const auto& line : lines_since(server_log, server_offset, 20,
                 {"termination-signal", "stopped transport=http", "shutdown-complete transport=http", "shutdown-timeout"}))
        {
            std::cout << line << "\n";
        }
        std::cout << (brand_command("--stop") + ": the daemon on port ") << *port << " stopped -- stopped pid(s): " << pid_list(target_pids) << "; after "
                  << waited_ms << " ms" << std::endl;
        if (targets.size() > 1)
        {
            std::cout << (brand_command("--stop") + ": warning -- ") << targets.size()
                      << " processes were named for this one port (the singleton holder and a different record pid)" << std::endl;
        }
        if (const auto after = matching ? read_daemon_record(record_path) : std::nullopt;
            after && after->pid == matching->pid && after->creation_time == matching->creation_time)
        {
            std::cout << (brand_command("--stop") + ": note -- ") << utf8_string(record_path)
                      << " still names that pid (the daemon did not remove it); it is stale and will be ignored" << std::endl;
        }
        return 0;
#else
        std::string error;
        const StopOptions options = parse_stop_options(rest_of(args), error);
        if (!error.empty())
        {
            std::cerr << (brand_command("--stop") + ": ") << error << ("\nusage: " + brand_command("--stop") + " [--port N] [--force]") << std::endl;
            return kExitUsage;
        }
        const auto record_path = daemon_record_path();
        const auto record = read_daemon_record(record_path);
        std::optional<int> port = options.port ? options.port : port_from_env();
        if (!port && record)
        {
            port = record->port;
        }
        if (!port)
        {
            std::cerr << (brand_command("--stop") + ": no port -- pass --port N (no KAARNE_HTTP_PORT, no ") << utf8_string(record_path) << ")" << std::endl;
            return kExitUsage;
        }

        // The process handles are taken BEFORE the stop is sent: a pid
        // cannot be reused while we hold its handle, so the exits we then
        // wait for belong to these daemons and nobody else. Which processes
        // they are: collect_targets.
        std::optional<DaemonRecord> matching;
        std::vector<Target> targets = collect_targets(*port, record, matching);
        const std::vector<std::uint32_t> target_pids = target_pid_list(targets);
        // Whose daemon this port's is (DaemonControl.hpp).
        const StopAuthority authority = stop_authority(*port, record);

        // The record that a person asked for a stop, on disk
        // BEFORE the event is opened or set, so a daemon that is gone, hung
        // or ends without a word still has a dated trace of the request.
        StopLog stop_log(daemon_control_log_path());
        {
            const ParentInfo parent = own_parent_info();
            stop_log.line("stop-requested port=" + std::to_string(*port) + " pid=" + std::to_string(self_pid())
                + " parent=" + std::to_string(parent.pid) + " parentImage=" + parent.image
                + " daemons=" + (target_pids.empty() ? std::string("none") : pid_list(target_pids))
                + " authority=" + (options.force && !authority.authorized ? std::string("forced") : authority.basis));
            std::cout << (brand_command("--stop") + ": this request is logged in ") << utf8_string(stop_log.path()) << std::endl;
        }
        const auto log_end = [&](const std::string& text) {
            stop_log.line(text + " port=" + std::to_string(*port) + " by=" + std::to_string(self_pid()));
        };

        if (touch_stop_event(*port, false) == StopEvent::absent)
        {
            if (!targets.empty())
            {
                log_end("no-stop-event daemons=" + pid_list(target_pids));
                close_targets(targets);
                std::cerr << (brand_command("--stop") + ": the daemon on port ") << *port << " (pid(s) " << pid_list(target_pids)
                          << ") has no stop event -- it predates `--stop` or has not finished starting. Not stopping it." << std::endl;
                return 1;
            }
            log_end("nothing-to-stop");
            std::cout << (brand_command("--stop") + ": no Kaarne daemon is running on port ") << *port << " (nothing to stop)" << std::endl;
            return kExitAlreadyRunningOrNothingToStop;
        }

        // Something serves this port -- is it ours?
        if (!authority.authorized && !options.force)
        {
            log_end("refused home=" + utf8_string(authority.own_home)
                + " daemonHome=" + (authority.daemon_home ? utf8_string(*authority.daemon_home) : std::string("unpublished"))
                + " daemons=" + (target_pids.empty() ? std::string("none") : pid_list(target_pids)));
            close_targets(targets);
            std::cerr << refusal_text(brand_command("--stop"), *port, authority) << std::endl;
            return kExitRefused;
        }
        const std::filesystem::path ticket_home = ticket_home_for(authority);
        if (!authority.authorized)
        {
            log_end("forced ticketHome=" + utf8_string(ticket_home)
                + " daemonHome=" + (authority.daemon_home ? utf8_string(*authority.daemon_home) : std::string("unpublished")));
            std::cout << (brand_command("--stop") + ": --force -- the daemon on port ") << *port << " is not this KAARNE_HOME's (" << utf8_string(authority.own_home)
                      << "); stopping it anyway (stop ticket in " << utf8_string(ticket_home) << ")" << std::endl;
        }

        // The record's server.log when it names this port's daemon, else
        // this process's own resolution (the same env gives the same path).
        const std::filesystem::path server_log =
            matching ? path_from_utf8(matching->server_log) : path_from_utf8(shared_server_log_path());
        const std::uintmax_t server_offset = server_log.empty() ? 0 : file_size_or_zero(server_log);
        const auto sent_at = std::chrono::steady_clock::now();
        // An event that vanished since the check above went with its
        // daemon: the wait below sees that exit.
        unsigned long send_error = 0;
        std::string ticket_error;
        if (send_stop_with_ticket(*port, ticket_home, !authority.authorized, &send_error, ticket_error) == StopEvent::send_failed)
        {
            log_end(ticket_error.empty() ? "send-failed error=" + std::to_string(send_error) : std::string("ticket-write-failed"));
            close_targets(targets);
            remove_leftover_ticket(ticket_home, *port);
            std::cerr << (brand_command("--stop") + ": ")
                      << (ticket_error.empty() ? "SetEvent failed error=" + std::to_string(send_error) : ticket_error + "; nothing was signalled")
                      << std::endl;
            return 1;
        }
        std::cout << (brand_command("--stop") + ": stop command sent to the daemon on port ") << *port;
        if (!targets.empty())
        {
            std::cout << " (pid(s) " << pid_list(target_pids) << ")";
        }
        std::cout << ", waiting up to " << kStopExitBudgetMs / 1000 << " s for it to exit ..." << std::endl;

        bool exited = false;
        if (!targets.empty())
        {
            std::vector<HANDLE> handles;
            for (const auto& target : targets)
            {
                if (handles.size() < MAXIMUM_WAIT_OBJECTS)
                {
                    handles.push_back(target.process);
                }
            }
            const DWORD wait = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), TRUE, kStopExitBudgetMs);
            exited = wait < WAIT_OBJECT_0 + handles.size();
            for (auto& target : targets)
            {
                GetExitCodeProcess(target.process, &target.exit_code);
            }
        }
        else
        {
            // No pid known (no record for this port, nothing of our image
            // listening): the event object exists exactly as long as the
            // daemon process holds it, so its disappearance is the exit
            // signal.
            const auto deadline = sent_at + std::chrono::milliseconds(kStopExitBudgetMs);
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (touch_stop_event(*port, false) == StopEvent::absent)
                {
                    exited = true;
                    break;
                }
                sleep_ms(100);
            }
        }
        close_targets(targets);
        remove_leftover_ticket(ticket_home, *port);
        const auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - sent_at).count();
        if (!exited)
        {
            std::vector<std::uint32_t> still_running;
            for (const auto& target : targets)
            {
                if (target.exit_code == STILL_ACTIVE)
                {
                    still_running.push_back(target.pid);
                }
            }
            log_end("not-exited after=" + std::to_string(waited_ms) + "ms still-running="
                + (still_running.empty() ? std::string("unknown") : pid_list(still_running)));
            std::cerr << (brand_command("--stop") + ": the daemon on port ") << *port << " did not exit within " << kStopExitBudgetMs / 1000 << " s"
                      << (still_running.empty() ? std::string() : " (still running: pid(s) " + pid_list(still_running) + ")")
                      << "; it is still running and was NOT killed. Its server.log shows how far the shutdown got: "
                      << utf8_string(server_log) << std::endl;
            return 1;
        }

        {
            std::string exit_codes;
            for (const auto& target : targets)
            {
                exit_codes += (exit_codes.empty() ? "" : ",") + std::to_string(target.exit_code);
            }
            log_end("stopped pid=" + (targets.empty() ? std::string("unknown") : pid_list(target_pids))
                + " exitCode=" + (targets.empty() ? std::string("unknown") : exit_codes) + " after=" + std::to_string(waited_ms) + "ms");
        }

        // The daemon's own closing lines -- the same text it wrote to
        // server.log, not a second rendering of it.
        for (const auto& line : lines_since(server_log, server_offset, 20,
                 {"stop-command-received", "stopped transport=http", "shutdown-complete transport=http", "shutdown-timeout"}))
        {
            std::cout << line << "\n";
        }
        std::cout << (brand_command("--stop") + ": the daemon on port ") << *port << " stopped";
        if (!targets.empty())
        {
            std::cout << " -- stopped pid(s):";
            for (std::size_t i = 0; i < targets.size(); ++i)
            {
                std::cout << (i == 0 ? " " : ", ") << targets[i].pid << " (exit code " << targets[i].exit_code << ")";
            }
            std::cout << ";";
        }
        else
        {
            std::cout << " (pid unknown: no daemon-process.json for this port and no Kaarne listener on it)";
        }
        std::cout << " after " << waited_ms << " ms" << std::endl;
        if (targets.size() > 1)
        {
            std::cout << (brand_command("--stop") + ": warning -- ") << targets.size()
                      << " daemons were serving this one port; a build with the port singleton refuses the second"
                      << std::endl;
        }
        if (const auto after = matching ? read_daemon_record(record_path) : std::nullopt;
            after && after->pid == matching->pid && after->creation_time == matching->creation_time)
        {
            std::cout << (brand_command("--stop") + ": note -- ") << utf8_string(record_path)
                      << " still names that pid (the daemon did not remove it); it is stale and will be ignored" << std::endl;
        }
        return 0;
#endif
    }
    // ---- kaarne --restart ----

    RestartOptions parse_restart_options(const std::vector<std::string>& rest, std::string& error)
    {
        error.clear();
        RestartOptions options;
        for (std::size_t i = 0; i < rest.size(); ++i)
        {
            const std::string& token = rest[i];
            if (token == "--json")
            {
                options.json = true;
                continue;
            }
            if (token == kForceFlag)
            {
                options.force = true;
                continue;
            }
            if (token != "--port" && token != "--force-after")
            {
                error = "unexpected argument \"" + token + "\" (accepted: --port N, --force-after S, --json, --force)";
                return {};
            }
            if (i + 1 >= rest.size())
            {
                error = token + " needs a number";
                return {};
            }
            const std::string& value = rest[++i];
            if (token == "--port")
            {
                options.port = parse_port_text(value);
                if (!options.port)
                {
                    error = "\"" + value + "\" is not a valid port number (1-65535)";
                    return {};
                }
                continue;
            }
            int seconds = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), seconds);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || seconds < 1 || seconds > 600)
            {
                error = "\"" + value + "\" is not a valid --force-after (1-600 seconds)";
                return {};
            }
            options.force_after_seconds = seconds;
        }
        return options;
    }

    RestartBudgets restart_budgets(std::optional<int> force_after_seconds)
    {
        RestartBudgets budgets;
        if (force_after_seconds)
        {
            budgets.stop_budget_ms = static_cast<long long>(*force_after_seconds) * 1000;
        }
        const auto seam = [](const char* name, long long& slot) {
            if (const auto text = getenv_string(name); text && !text->empty())
            {
                long long value = 0;
                const auto parsed = std::from_chars(text->data(), text->data() + text->size(), value);
                if (parsed.ec == std::errc{} && parsed.ptr == text->data() + text->size() && value > 0)
                {
                    slot = value;
                }
            }
        };
        seam("KAARNE_RESTART_STOP_BUDGET_MS", budgets.stop_budget_ms);
        seam("KAARNE_RESTART_STUCK_MS", budgets.stuck_ms);
        seam("KAARNE_RESTART_HARD_CAP_MS", budgets.hard_cap_ms);
        seam("KAARNE_RESTART_PORT_FREE_MS", budgets.port_free_ms);
        budgets.hard_cap_ms = std::max(budgets.hard_cap_ms, budgets.stop_budget_ms);
        return budgets;
    }

    RestartStep restart_step(long long elapsed_ms, long long quiet_ms, const RestartBudgets& budgets)
    {
        if (elapsed_ms >= budgets.hard_cap_ms)
        {
            return RestartStep::kill_hard_cap;
        }
        if (elapsed_ms >= budgets.stop_budget_ms && quiet_ms >= budgets.stuck_ms)
        {
            return RestartStep::kill_stuck;
        }
        return RestartStep::wait;
    }

    int run_restart(const std::vector<std::string>& args)
    {
#ifndef _WIN32
        (void)args;
        std::cerr << (brand_command("--restart") + ": only supported on Windows (restart the systemd unit elsewhere)") << std::endl;
        return kExitUsage;
#else
        std::string error;
        const RestartOptions options = parse_restart_options(rest_of(args), error);
        if (!error.empty())
        {
            std::cerr << (brand_command("--restart") + ": ") << error << ("\nusage: " + brand_command("--restart") + " [--port N] [--force-after S] [--json] [--force]") << std::endl;
            return kExitUsage;
        }
        // --json: stdout carries exactly one JSON object; all prose goes to stderr.
        std::ostream& out = options.json ? std::cerr : std::cout;
        const auto record_path = daemon_record_path();
        const auto record = read_daemon_record(record_path);
        std::optional<int> port = options.port ? options.port : port_from_env();
        if (!port && record)
        {
            port = record->port;
        }
        if (!port)
        {
            std::cerr << (brand_command("--restart") + ": no port -- pass --port N (no KAARNE_HTTP_PORT, no ") << utf8_string(record_path) << ")" << std::endl;
            return kExitUsage;
        }
        const RestartBudgets budgets = restart_budgets(options.force_after_seconds);

        // How the new daemon is launched: this port's record, even when its
        // daemon is already gone (a crashed daemon restarts as it was run).
        std::optional<DaemonRecord> launch;
        if (record && record->port == *port)
        {
            launch = record;
        }
        const bool replay = launch && launch->has_launch_context;

        // Handles BEFORE anything is sent (see collect_targets), and the
        // record's own daemon pinned for the kill fallback -- the only
        // process that fallback may ever act on (pin_record_daemon).
        std::optional<Platform::ProcessHandle> pinned = launch ? pin_record_daemon(*launch) : std::nullopt;
        std::optional<DaemonRecord> matching;
        std::vector<Target> targets = collect_targets(*port, record, matching);
        const std::vector<std::uint32_t> target_pids = target_pid_list(targets);
        // Whose daemon this port's is (DaemonControl.hpp).
        const StopAuthority authority = stop_authority(*port, record);
        const std::filesystem::path ticket_home = ticket_home_for(authority);
        // Where to probe the old daemon: its recorded bind (a wildcard is
        // reached on loopback), else this process's rule.
        const std::string host = matching && !matching->bind.empty() && matching->bind != "0.0.0.0" && matching->bind != "::"
                && matching->bind != "[::]"
            ? matching->bind
            : probe_host();

        nlohmann::json report{
            {"port", *port},
            {"stopped", "none"},
            {"killedPid", nullptr},
            {"killReason", nullptr},
            {"oldPids", target_pids},
            {"newPid", nullptr},
            {"serverLog", nullptr},
            {"waitedMs", 0},
            {"launchContext", replay ? "record" : "inherited"},
        };
        const auto finish = [&](int code, const std::string& error_text) {
            report["exitCode"] = code;
            if (!error_text.empty())
            {
                report["error"] = error_text;
                std::cerr << (brand_command("--restart") + ": ") << error_text << std::endl;
            }
            if (options.json)
            {
                std::cout << report.dump() << std::endl;
            }
            return code;
        };

        StopLog stop_log(daemon_control_log_path(), brand_command("--restart"));
        {
            const ParentInfo parent = own_parent_info();
            stop_log.line("restart-requested port=" + std::to_string(*port) + " pid=" + std::to_string(self_pid())
                + " parent=" + std::to_string(parent.pid) + " parentImage=" + parent.image
                + " daemons=" + (target_pids.empty() ? std::string("none") : pid_list(target_pids))
                + " budgetMs=" + std::to_string(budgets.stop_budget_ms) + " stuckMs=" + std::to_string(budgets.stuck_ms)
                + " capMs=" + std::to_string(budgets.hard_cap_ms)
                + " authority=" + (options.force && !authority.authorized ? std::string("forced") : authority.basis));
            out << (brand_command("--restart") + ": this request is logged in ") << utf8_string(stop_log.path()) << std::endl;
        }
        const auto log_end = [&](const std::string& text) {
            stop_log.line(text + " port=" + std::to_string(*port) + " by=" + std::to_string(self_pid()));
        };
        if (!replay)
        {
            out << (brand_command("--restart") + ": warning -- ")
                << (launch ? "this port's daemon record predates launch-context recording"
                           : "there is no daemon record for this port")
                << ", so the new daemon inherits THIS process's environment and working directory" << std::endl;
        }

        const bool event_present = touch_stop_event(*port, false) != StopEvent::absent;
        const std::filesystem::path server_log = matching ? path_from_utf8(matching->server_log)
            : launch                                     ? path_from_utf8(launch->server_log)
                                                         : path_from_utf8(shared_server_log_path());
        const auto ms_between = [](std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point to) {
            return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count());
        };

        if (targets.empty() && !event_present)
        {
            log_end("nothing-to-stop");
            out << (brand_command("--restart") + ": no Kaarne daemon is running on port ") << *port << " (nothing to stop)" << std::endl;
        }
        else if (!authority.authorized && !options.force)
        {
            // Nothing is signalled, killed or started.
            log_end("refused home=" + utf8_string(authority.own_home)
                + " daemonHome=" + (authority.daemon_home ? utf8_string(*authority.daemon_home) : std::string("unpublished"))
                + " daemons=" + (target_pids.empty() ? std::string("none") : pid_list(target_pids)));
            close_targets(targets);
            report["stopped"] = "refused";
            return finish(kExitRefused, refusal_text(brand_command("--restart"), *port, authority).substr((brand_command("--restart") + ": ").size()));
        }
        else
        {
            if (!authority.authorized)
            {
                log_end("forced ticketHome=" + utf8_string(ticket_home)
                    + " daemonHome=" + (authority.daemon_home ? utf8_string(*authority.daemon_home) : std::string("unpublished")));
                out << (brand_command("--restart") + ": --force -- the daemon on port ") << *port << " is not this KAARNE_HOME's (" << utf8_string(authority.own_home)
                    << "); restarting it anyway (stop ticket in " << utf8_string(ticket_home)
                    << "; the new daemon starts with THIS process's launch context)" << std::endl;
            }
            const std::uintmax_t server_offset = server_log.empty() ? 0 : file_size_or_zero(server_log);
            std::string ticket_error;
            bool signalled = event_present
                && send_stop_with_ticket(*port, ticket_home, !authority.authorized, nullptr, ticket_error) == StopEvent::sent;
            if (!ticket_error.empty())
            {
                log_end("ticket-write-failed");
                close_targets(targets);
                report["stopped"] = "not-stopped";
                return finish(1, ticket_error + "; nothing was signalled, killed or started");
            }
            out << (brand_command("--restart") + ": stop command ") << (signalled ? "sent" : "NOT sent yet (no stop event)") << " to the daemon on port "
                << *port << (targets.empty() ? std::string() : " (pid(s) " + pid_list(target_pids) + ")") << "; waiting up to "
                << budgets.stop_budget_ms / 1000 << " s, or up to " << budgets.hard_cap_ms / 1000 << " s while it is still making progress ..."
                << std::endl;

            const auto sent_at = std::chrono::steady_clock::now();
            auto last_progress = sent_at;
            std::uintmax_t last_size = server_offset;
            auto next_probe = sent_at + std::chrono::seconds(1);
            RestartStep step = RestartStep::wait;
            bool exited = false;
            long long quiet_ms = 0;
            for (;;)
            {
                if (!targets.empty())
                {
                    exited = std::all_of(
                        targets.begin(), targets.end(), [](const Target& t) { return WaitForSingleObject(t.process, 0) == WAIT_OBJECT_0; });
                }
                else
                {
                    // No pid known: the event exists exactly as long as the
                    // daemon process holds it (run_stop's pid-less rule).
                    exited = touch_stop_event(*port, false) == StopEvent::absent;
                }
                if (exited)
                {
                    break;
                }
                if (!signalled)
                {
                    // A daemon still starting up creates its event late.
                    if (send_stop_with_ticket(*port, ticket_home, !authority.authorized, nullptr, ticket_error) == StopEvent::sent)
                    {
                        signalled = true;
                        log_end("stop-sent-late after=" + std::to_string(ms_between(sent_at, std::chrono::steady_clock::now())) + "ms");
                    }
                }
                if (!server_log.empty())
                {
                    if (const auto size = file_size_or_zero(server_log); size != last_size)
                    {
                        last_size = size;
                        last_progress = std::chrono::steady_clock::now();
                    }
                }
                if (std::chrono::steady_clock::now() >= next_probe)
                {
                    if (probe_version(host, *port, 1).answered)
                    {
                        last_progress = std::chrono::steady_clock::now();
                    }
                    next_probe = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                }
                const auto now = std::chrono::steady_clock::now();
                quiet_ms = ms_between(last_progress, now);
                step = restart_step(ms_between(sent_at, now), quiet_ms, budgets);
                if (step != RestartStep::wait)
                {
                    break;
                }
                sleep_ms(250);
            }
            remove_leftover_ticket(ticket_home, *port);
            const long long waited_ms = ms_between(sent_at, std::chrono::steady_clock::now());
            report["waitedMs"] = waited_ms;
            for (auto& target : targets)
            {
                GetExitCodeProcess(target.process, &target.exit_code);
            }

            if (exited)
            {
                std::string exit_codes;
                for (const auto& target : targets)
                {
                    exit_codes += (exit_codes.empty() ? "" : ",") + std::to_string(target.exit_code);
                }
                log_end("stopped pid=" + (targets.empty() ? std::string("unknown") : pid_list(target_pids))
                    + " exitCode=" + (targets.empty() ? std::string("unknown") : exit_codes) + " after=" + std::to_string(waited_ms) + "ms");
                for (const auto& line : lines_since(server_log, server_offset, 6,
                         {"stop-command-received", "stopped transport=http", "shutdown-complete transport=http", "shutdown-timeout"}))
                {
                    out << line << "\n";
                }
                out << (brand_command("--restart") + ": the daemon on port ") << *port << " stopped cleanly after " << waited_ms << " ms" << std::endl;
                report["stopped"] = "clean";
            }
            else
            {
                const char* reason = step == RestartStep::kill_hard_cap ? "hard-cap" : "stuck";
                std::vector<std::uint32_t> unkillable;
                bool kill_pinned = false;
                for (const auto& target : targets)
                {
                    if (target.exit_code == STILL_ACTIVE)
                    {
                        const bool is_pinned = pinned && static_cast<std::uint32_t>(pinned->pid()) == target.pid;
                        kill_pinned = kill_pinned || is_pinned;
                        if (!is_pinned)
                        {
                            unkillable.push_back(target.pid);
                        }
                    }
                }
                if (!unkillable.empty() || !kill_pinned)
                {
                    const std::string who = unkillable.empty() ? std::string("unknown (no pid: something holds the stop event)") : pid_list(unkillable);
                    log_end("not-killed pids=" + who + " reason=" + reason + " after=" + std::to_string(waited_ms) + "ms quietFor="
                        + std::to_string(quiet_ms) + "ms");
                    close_targets(targets);
                    report["stopped"] = "not-stopped";
                    return finish(kExitOldDaemonStillThere,
                        "the daemon on port " + std::to_string(*port) + " did not stop (" + reason + ") and pid(s) " + who
                            + " are not the daemon record's creation-time-verified process of this image, so they were NOT killed; nothing was "
                              "started");
                }
                const auto killed_pid = static_cast<std::uint32_t>(pinned->pid());
                log_end("kill-fallback pid=" + std::to_string(killed_pid) + " reason=" + reason + " after=" + std::to_string(waited_ms)
                    + "ms quietFor=" + std::to_string(quiet_ms) + "ms");
                if (const auto killed = pinned->terminate(); !killed.ok)
                {
                    log_end("kill-failed pid=" + std::to_string(killed_pid) + " error=" + std::to_string(killed.os_error)
                        + (killed.access_denied ? " (access denied)" : ""));
                    close_targets(targets);
                    report["stopped"] = "not-stopped";
                    return finish(kExitOldDaemonStillThere,
                        std::string(Platform::ProcessHandle::terminate_api_name()) + "(pid " + std::to_string(killed_pid) + ") failed error="
                            + std::to_string(killed.os_error) + "; nothing was started");
                }
                if (pinned->wait_exit(std::chrono::seconds(10)) != Platform::ProcessHandle::WaitResult::exited)
                {
                    log_end("kill-not-exited pid=" + std::to_string(killed_pid));
                    close_targets(targets);
                    report["stopped"] = "not-stopped";
                    return finish(kExitOldDaemonStillThere,
                        "pid " + std::to_string(killed_pid) + " was terminated but has not exited after 10 s; nothing was started");
                }
                log_end("killed pid=" + std::to_string(killed_pid));
                report["killedPid"] = killed_pid;
                report["killReason"] = reason;
                out << (brand_command("--restart") + ": previous daemon did not stop, killed pid ") << killed_pid << " ("
                    << (step == RestartStep::kill_hard_cap
                               ? "still running at the " + std::to_string(budgets.hard_cap_ms / 1000) + " s cap"
                               : "no progress for " + std::to_string(quiet_ms) + " ms after the " + std::to_string(budgets.stop_budget_ms / 1000)
                                   + " s stop budget")
                    << ")" << std::endl;
                // A killed daemon never removed its own record.
                (void)remove_daemon_record_if_owned(record_path, launch->pid, launch->creation_time);
                report["stopped"] = "killed";
            }
        }
        close_targets(targets);

        // The port must be free before the new daemon tries to bind it: no
        // listener, and nobody owning the singleton (a killed owner leaves it
        // abandoned, which singleton_held_elsewhere already reads as free).
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budgets.port_free_ms);
            for (;;)
            {
                const auto listeners = listening_pids(*port);
                const bool held = singleton_held_elsewhere(*port);
                if (listeners.empty() && !held)
                {
                    break;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    log_end("port-not-free listeners=" + (listeners.empty() ? std::string("none") : pid_list(listeners))
                        + " singletonHeld=" + (held ? "true" : "false"));
                    if (report["stopped"] == "none")
                    {
                        report["stopped"] = "not-stopped";
                    }
                    return finish(kExitOldDaemonStillThere,
                        "port " + std::to_string(*port) + " is still in use after " + std::to_string(budgets.port_free_ms / 1000) + " s (listener pid(s) "
                            + (listeners.empty() ? std::string("none") : pid_list(listeners)) + ", singleton " + (held ? "held" : "free")
                            + "); nothing was started");
                }
                sleep_ms(100);
            }
        }

        out << (brand_command("--restart") + ": starting the new daemon on port ") << *port
            << (replay ? " with the recorded launch context (cwd " + launch->cwd + ")" : std::string()) << " ..." << std::endl;
        if (replay)
        {
            if (const std::string warning = apply_launch_context(*launch); !warning.empty())
            {
                out << (brand_command("--restart") + ": warning -- ") << warning << std::endl;
            }
        }
        const std::vector<std::string> child_args{kDetachedChildFlag, "--port", std::to_string(*port)};
        const DetachResult started = detach_daemon(*port, child_args, out, std::cerr);
        if (started.exit_code != 0)
        {
            log_end("restart-start-failed");
            return finish(1, "the previous daemon is gone but the new one did not start -- see the lines above and the daemon-stdout.log they name");
        }
        if (started.pid)
        {
            report["newPid"] = *started.pid;
        }
        if (!started.server_log.empty())
        {
            report["serverLog"] = started.server_log;
        }
        log_end("restart-started newPid=" + (started.pid ? std::to_string(*started.pid) : std::string("unknown"))
            + (started.already_running ? " alreadyRunning=true" : ""));
        out << (brand_command("--restart") + ": done -- stopped=") << report["stopped"].get<std::string>()
            << (report["killedPid"].is_null() ? std::string() : " killedPid=" + std::to_string(report["killedPid"].get<std::uint32_t>()))
            << " newPid=" << (started.pid ? std::to_string(*started.pid) : std::string("unknown")) << std::endl;
        return finish(0, "");
#endif
    }
    // ---- The kind-parameterised control surface (model-host process) ----

    ControlTarget http_daemon_target(int port)
    {
        return ControlTarget{ProcessKind::http_daemon, std::to_string(port)};
    }

    ControlTarget model_host_target(const std::filesystem::path& home)
    {
        return ControlTarget{ProcessKind::model_host, home_key(home)};
    }

    std::string home_key(const std::filesystem::path& home)
    {
        // ASCII-lowercased everywhere: Windows paths are case-insensitive
        // (same_home's rule), and off Windows the named objects this key
        // names do not exist at all.
        std::string text = normal_home_text(home);
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::uint64_t hash = 14695981039346656037ull; // FNV-1a 64
        for (const unsigned char c : text)
        {
            hash ^= c;
            hash *= 1099511628211ull;
        }
        char out[17];
        std::snprintf(out, sizeof(out), "%016llx", static_cast<unsigned long long>(hash));
        return out;
    }

    std::wstring stop_event_name(const ControlTarget& target)
    {
        const std::wstring key(target.key.begin(), target.key.end()); // ASCII: digits or hex
        return (target.kind == ProcessKind::http_daemon ? L"Local\\Kaarne-daemon-stop-" : L"Local\\Kaarne-model-host-stop-") + key;
    }

    std::wstring singleton_mutex_name(const ControlTarget& target)
    {
        const std::wstring key(target.key.begin(), target.key.end());
        return (target.kind == ProcessKind::http_daemon ? L"Local\\Kaarne-daemon-" : L"Local\\Kaarne-model-host-") + key;
    }

    std::filesystem::path record_path(ProcessKind kind, const std::filesystem::path& home)
    {
        return home / (kind == ProcessKind::http_daemon ? "daemon-process.json" : "model-host-process.json");
    }

    std::filesystem::path stdout_log_path(ProcessKind kind, const std::filesystem::path& home)
    {
        return home / (kind == ProcessKind::http_daemon ? "daemon-stdout.log" : "model-host-stdout.log");
    }

    std::filesystem::path stop_ticket_path(const ControlTarget& target, const std::filesystem::path& home)
    {
        return target.kind == ProcessKind::http_daemon ? stop_ticket_path(home, std::stoi(target.key)) : home / "model-host-stop-ticket.json";
    }

    bool write_stop_ticket(const ControlTarget& target, const std::filesystem::path& home, const StopTicket& ticket)
    {
        return write_ticket_file(home, stop_ticket_path(target, home), ticket);
    }

    TicketCheck consume_stop_ticket(const ControlTarget& target, const std::filesystem::path& home, long long now_ms, std::string& detail)
    {
        const int port = target.kind == ProcessKind::http_daemon ? std::stoi(target.key) : 0;
        return consume_ticket_file(stop_ticket_path(target, home), home, port, now_ms, detail);
    }

    // One body on both OSes -- launch_detached_child / prepare_stdout_log are the Windows
    // (CreateProcessW) or the POSIX (Platform::spawn_daemon) arm of the anonymous namespace; the rest is identity
    // (pid + start token) and files.
    DetachOutcome detach_process(const DetachRequest& request, std::ostream& out, std::ostream& err)
    {
        DetachOutcome result;
        const auto already_running = [&](const std::string& evidence, std::optional<std::uint32_t> pid) {
            out << request.label << ": already running (pid " << (pid ? std::to_string(*pid) : std::string("unknown")) << ") -- " << evidence
                << "; nothing started.\n  stop it with:          " << request.stop_hint << std::endl;
            result.exit_code = 0;
            result.pid = pid;
            result.already_running = true;
            return result;
        };
        const auto live_record_pid = [&]() -> std::optional<std::uint32_t> {
            const auto record = read_daemon_record(request.record);
            return record && record_process_is_live(*record) ? std::optional<std::uint32_t>(record->pid) : std::nullopt;
        };
        if (const auto pid = live_record_pid())
        {
            return already_running(utf8_string(request.record.filename()) + " names a live " + request.what, pid);
        }
        if (singleton_held_elsewhere(request.target))
        {
            return already_running("another process holds the " + request.what + " singleton for this KAARNE_HOME", live_record_pid());
        }

        prepare_stdout_log(request.stdout_log);
        const std::uintmax_t stdout_offset = file_size_or_zero(request.stdout_log);
        const std::string header = "[" + utc_stamp("%Y-%m-%d %H:%M:%SZ") + "] " + (request.log_label.empty() ? request.label : request.log_label) + " (parent pid " + std::to_string(self_pid())
            + ") launching the detached " + request.what + "\r\n";
        const auto launched = launch_detached_child(request.child_args, request.stdout_log, header, request.label, request.what, err, false);
        if (!launched)
        {
            return result;
        }
        // Named by (pid, start token) from here on: a reused pid is never
        // mistaken for the child.
        const auto child_pid = static_cast<std::uint32_t>(launched->pid);
        const auto child_gone = [&] {
            return launched->start_token != 0 && !Platform::is_same_process_alive(static_cast<long long>(child_pid), launched->start_token);
        };
        const auto deadline = std::chrono::steady_clock::now() + request.ready_budget;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (child_gone())
            {
                if (singleton_held_elsewhere(request.target))
                {
                    // Two launchers raced past the checks above; the other one's child won.
                    return already_running("this launch lost the singleton to a concurrent start", live_record_pid());
                }
                err << request.label << ": the " << request.what << " (pid " << child_pid << ") exited before it was up\n";
                print_tail(err, "stdout/stderr", request.stdout_log, stdout_offset);
                err << std::flush;
                return result;
            }
            // The child writes its record only once it owns the singleton
            // and its stop listener runs.
            if (const auto record = read_daemon_record(request.record); record && record->pid == child_pid)
            {
                out << "Kaarne " << request.what << " detached: pid=" << child_pid << "\n"
                    << "  stdout/stderr:         " << utf8_string(request.stdout_log) << "\n"
                    << "  record:                " << utf8_string(request.record) << "\n"
                    << "  stop it with:          " << request.stop_hint << std::endl;
                result.exit_code = 0;
                result.pid = child_pid;
                return result;
            }
            sleep_ms(100);
        }
        err << request.label << ": the " << request.what << " (pid " << child_pid << ") did not write " << utf8_string(request.record)
            << " within " << std::chrono::duration_cast<std::chrono::seconds>(request.ready_budget).count()
            << " s. It is still running and was NOT stopped -- check the log below, then `" << request.stop_hint
            << "` if it should not be up.\n";
        print_tail(err, "stdout/stderr", request.stdout_log, stdout_offset);
        err << std::flush;
        result.pid = child_pid;
        return result;
    }

#ifndef _WIN32
    int stop_process(const StopRequest& request, std::ostream& out, std::ostream& err)
    {
        // The POSIX arm -- SIGTERM to the identity-proven (pid, start token) the target's singleton
        // lock and its record name, then the same wait and the same daemon-control.log lines as the Windows arm.
        // Addressed by the home itself (the target is derived from it), so there is no cross-home authority to check.
        // Never kills.
        const auto record = read_daemon_record(request.record);
        const bool live = record && record_process_is_live(*record);
        const auto holder = singleton_holder(request.target);
        std::vector<SignalTarget> targets = collect_signal_targets(holder, record, true);
        const std::vector<std::uint32_t> target_pids = signal_target_pids(targets);
        const std::string who = targets.empty() ? std::string("none") : pid_list(target_pids);
        StopLog stop_log(daemon_control_log_path(), (request.log_label.empty() ? request.label : request.log_label));
        {
            const ParentInfo parent = own_parent_info();
            stop_log.line("stop-requested kind=model-host home=" + utf8_string(request.home) + " pid=" + std::to_string(self_pid())
                + " parent=" + std::to_string(parent.pid) + " parentImage=" + parent.image + " process=" + who);
        }
        const auto log_end = [&](const std::string& text) {
            stop_log.line(text + " kind=model-host by=" + std::to_string(self_pid()));
        };

        if (targets.empty())
        {
            if (holder || live)
            {
                log_end("no-identity process=" + (live ? std::to_string(record->pid) : std::string("unknown")));
                err << request.label << ": the " << request.what << " singleton is held, but no live identity (pid + start token) is readable "
                    << "-- it has not finished starting. Not stopping it." << std::endl;
                return 1;
            }
            log_end("nothing-to-stop");
            out << request.label << ": no " << request.what << " is running for KAARNE_HOME " << utf8_string(request.home)
                << " (nothing to stop)" << std::endl;
            return kExitAlreadyRunningOrNothingToStop;
        }
        const auto sent_at = std::chrono::steady_clock::now();
        if (const std::string failures = send_sigterm(targets); !failures.empty())
        {
            log_end("send-failed " + failures);
            err << request.label << ": SIGTERM could not be sent (" << failures << ")" << std::endl;
            return 1;
        }
        out << request.label << ": SIGTERM sent to the " << request.what << " (pid " << who << "), waiting up to " << request.exit_budget_ms / 1000
            << " s for it to exit ..." << std::endl;
        const std::vector<std::uint32_t> still_running = wait_targets_gone(targets, std::chrono::milliseconds(request.exit_budget_ms));
        const auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - sent_at).count();
        if (!still_running.empty())
        {
            log_end("not-exited after=" + std::to_string(waited_ms) + "ms process=" + pid_list(still_running));
            err << request.label << ": the " << request.what << " (pid " << pid_list(still_running) << ") did not exit within "
                << request.exit_budget_ms / 1000 << " s; it is still running and was NOT killed" << std::endl;
            return 1;
        }
        log_end("stopped process=" + who + " after=" + std::to_string(waited_ms) + "ms");
        out << request.label << ": the " << request.what << " stopped -- pid " << who << " after " << waited_ms << " ms" << std::endl;
        return 0;
    }
#else
    int stop_process(const StopRequest& request, std::ostream& out, std::ostream& err)
    {
        // Named BEFORE anything is sent, by the record's (pid, creation
        // time): the exit we then wait for is that process's, never a
        // successor that reused the pid. Never killed.
        const auto record = read_daemon_record(request.record);
        const bool live = record && record_process_is_live(*record);
        const std::string who = live ? std::to_string(record->pid) : std::string("none");
        StopLog stop_log(daemon_control_log_path(), (request.log_label.empty() ? request.label : request.log_label));
        {
            const ParentInfo parent = own_parent_info();
            stop_log.line("stop-requested kind=model-host home=" + utf8_string(request.home) + " pid=" + std::to_string(self_pid())
                + " parent=" + std::to_string(parent.pid) + " parentImage=" + parent.image + " process=" + who);
        }
        const auto log_end = [&](const std::string& text) {
            stop_log.line(text + " kind=model-host by=" + std::to_string(self_pid()));
        };

        if (touch_stop_event(request.target, false) == StopEvent::absent)
        {
            if (live)
            {
                log_end("no-stop-event process=" + who);
                err << request.label << ": the " << request.what << " (pid " << who
                    << ") has no stop event -- it has not finished starting. Not stopping it." << std::endl;
                return 1;
            }
            log_end("nothing-to-stop");
            out << request.label << ": no " << request.what << " is running for KAARNE_HOME " << utf8_string(request.home)
                << " (nothing to stop)" << std::endl;
            return kExitAlreadyRunningOrNothingToStop;
        }

        const auto ticket_path = stop_ticket_path(request.target, request.home);
        const auto remove_ticket = [&] {
            std::error_code ec;
            std::filesystem::remove(ticket_path, ec);
        };
        if (!write_stop_ticket(request.target, request.home, StopTicket{0, self_pid(), system_now_ms(), false}))
        {
            log_end("ticket-write-failed");
            err << request.label << ": could not write the stop ticket " << utf8_string(ticket_path) << "; nothing was signalled" << std::endl;
            return 1;
        }
        unsigned long send_error = 0;
        if (touch_stop_event(request.target, true, &send_error) == StopEvent::send_failed)
        {
            log_end("send-failed error=" + std::to_string(send_error));
            remove_ticket();
            err << request.label << ": SetEvent failed error=" << send_error << std::endl;
            return 1;
        }
        out << request.label << ": stop command sent to the " << request.what << (live ? " (pid " + who + ")" : std::string())
            << ", waiting up to " << request.exit_budget_ms / 1000 << " s for it to exit ..." << std::endl;

        const auto sent_at = std::chrono::steady_clock::now();
        bool exited = false;
        if (live)
        {
            exited = Platform::wait_process_gone(
                static_cast<long long>(record->pid), record->creation_time, std::chrono::milliseconds(request.exit_budget_ms));
        }
        else
        {
            // No live record: the event exists exactly as long as the process
            // holding it does.
            const auto deadline = sent_at + std::chrono::milliseconds(request.exit_budget_ms);
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (touch_stop_event(request.target, false) == StopEvent::absent)
                {
                    exited = true;
                    break;
                }
                sleep_ms(100);
            }
        }
        remove_ticket();
        const auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - sent_at).count();
        if (!exited)
        {
            log_end("not-exited after=" + std::to_string(waited_ms) + "ms process=" + who);
            err << request.label << ": the " << request.what << " (pid " << who << ") did not exit within " << request.exit_budget_ms / 1000
                << " s; it is still running and was NOT killed" << std::endl;
            return 1;
        }
        log_end("stopped process=" + who + " after=" + std::to_string(waited_ms) + "ms");
        out << request.label << ": the " << request.what << " stopped" << (live ? " -- pid " + who : std::string(" (pid unknown)")) << " after "
            << waited_ms << " ms" << std::endl;
        return 0;
    }
#endif

    // ---------------------------------------------------------------
    // See
    // DaemonControl.hpp for the design. OS-neutral: the process watch, the
    // clock and the process table are Platform:: (ProcessTable.hpp); on POSIX
    // ProcessWatch::open answers `unsupported` and the witness says so.
    // ---------------------------------------------------------------
    namespace
    {
        [[nodiscard]] bool all_digits(const std::string& text)
        {
            return !text.empty() && std::all_of(text.begin(), text.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
        }

        // The witness's own lines: "<utc ms> <text>\n" each, the whole
        // block in ONE atomic append. A failed append is reported on stderr
        // (the witness's stdout/stderr is daemon-stdout.log) and changes
        // nothing else.
        void witness_append(const std::filesystem::path& log, const std::vector<std::string>& lines)
        {
            const std::string stamp = utc_stamp_ms();
            std::string block;
            for (const auto& line : lines)
            {
                block += stamp + ' ' + line + '\n';
            }
            if (!append_text_atomically(log, block))
            {
                std::cerr << (brand_command("--witness-daemon") + ": could not append to ") << utf8_string(log) << std::endl;
            }
        }

        [[nodiscard]] std::string token_text(std::uint64_t token)
        {
            const std::string text = Platform::format_start_token_ms(token);
            return text.empty() ? std::string("unknown") : text;
        }

        // "+1.234s" / "-0.050s": `created` relative to `death`, both on the start-token clock.
        [[nodiscard]] std::string signed_seconds(std::uint64_t created, std::uint64_t death, std::uint64_t units_per_ms)
        {
            if (units_per_ms == 0)
            {
                return "unknown";
            }
            const long long diff_ms = created >= death ? static_cast<long long>((created - death) / units_per_ms)
                                                       : -static_cast<long long>((death - created) / units_per_ms);
            const long long magnitude = diff_ms < 0 ? -diff_ms : diff_ms;
            char out[40];
            std::snprintf(out, sizeof(out), "%c%lld.%03llds", diff_ms < 0 ? '-' : '+', magnitude / 1000, magnitude % 1000);
            return out;
        }

        [[nodiscard]] std::string file_name_of(const std::string& image)
        {
            if (image.empty())
            {
                return "unknown";
            }
            return utf8_string(path_from_utf8(image).filename());
        }

        // Whether a stop-requested / restart-requested line appended to `log`
        // after `offset` names `pid` in its daemons= list.
        [[nodiscard]] bool stop_request_seen(const std::filesystem::path& log, std::uintmax_t offset, std::uint32_t pid)
        {
            const std::string wanted = std::to_string(pid);
            for (const auto& line : lines_since(log, offset, 1000, {"stop-requested", "restart-requested"}))
            {
                const auto at = line.find(" daemons=");
                if (at == std::string::npos)
                {
                    continue;
                }
                const auto begin = at + 9;
                const auto end = line.find(' ', begin);
                std::stringstream list(line.substr(begin, end == std::string::npos ? std::string::npos : end - begin));
                for (std::string item; std::getline(list, item, ',');)
                {
                    if (item == wanted)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        struct CensusEntry
        {
            long long pid = 0;
            long long parent_pid = 0;
            std::uint64_t created = 0;
            std::string parent_image;
            std::string image;
        };

        struct Census
        {
            std::vector<CensusEntry> entries;
            std::size_t omitted = 0; // past max_census_entries
            std::size_t undated = 0; // processes whose creation time could not be read (protected/system)
            int snapshots = 0;
        };

        // READ-ONLY: Platform::snapshot_processes, plus one start-token and
        // image-path read per newly seen process. Nothing is ever signalled.
        // Polls every poll_interval until census_window has passed since the
        // call. `death` and `units_per_ms` are on the start-token clock.
        [[nodiscard]] Census take_census(const WitnessOptions& options, std::uint64_t death, std::uint64_t units_per_ms)
        {
            Census census;
            const std::uint64_t lookback_units = static_cast<std::uint64_t>(options.census_lookback.count()) * units_per_ms;
            const std::uint64_t window_units = static_cast<std::uint64_t>(options.census_window.count()) * units_per_ms;
            const std::uint64_t low = death > lookback_units ? death - lookback_units : 0;
            const std::uint64_t high = death + window_units;
            const long long own_pid = Platform::current_pid();
            // (pid, parent, snapshot image) -> creation time (0 = unreadable). A pid
            // reused between two polls shows up with a new parent or image, so it is
            // read again.
            using Key = std::tuple<long long, long long, std::string>;
            std::map<Key, std::uint64_t> created_of;
            std::set<Key> undated;
            std::set<std::pair<long long, std::uint64_t>> listed;
            const auto deadline = std::chrono::steady_clock::now() + options.census_window;
            while (true)
            {
                const auto snapshot = Platform::snapshot_processes(false);
                ++census.snapshots;
                std::map<long long, std::string> image_of;
                for (const auto& process : snapshot)
                {
                    image_of[process.pid] = process.image;
                }
                for (const auto& process : snapshot)
                {
                    if (process.pid <= 0 || process.pid == own_pid)
                    {
                        continue;
                    }
                    const Key key{process.pid, process.parent_pid, process.image};
                    auto it = created_of.find(key);
                    if (it == created_of.end())
                    {
                        it = created_of.emplace(key, Platform::start_token(process.pid).value_or(0)).first;
                    }
                    const std::uint64_t created = it->second;
                    if (created == 0)
                    {
                        undated.insert(key);
                        continue;
                    }
                    if (created < low || created > high || !listed.emplace(process.pid, created).second)
                    {
                        continue;
                    }
                    CensusEntry entry;
                    entry.pid = process.pid;
                    entry.parent_pid = process.parent_pid;
                    entry.created = created;
                    entry.image = Platform::process_image_path(process.pid);
                    if (entry.image.empty())
                    {
                        entry.image = process.image.empty() ? std::string("unknown") : process.image;
                    }
                    const auto parent = image_of.find(process.parent_pid);
                    entry.parent_image = parent != image_of.end() ? file_name_of(parent->second) : std::string("gone");
                    census.entries.push_back(std::move(entry));
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    break;
                }
                std::this_thread::sleep_for(options.poll_interval);
            }
            census.undated = undated.size();
            // Bounded output: keep the max_census_entries entries created CLOSEST
            // to the death (a killer is created just before it), count the rest.
            if (census.entries.size() > options.max_census_entries)
            {
                const auto distance = [death](const CensusEntry& e) { return e.created >= death ? e.created - death : death - e.created; };
                std::nth_element(census.entries.begin(), census.entries.begin() + static_cast<std::ptrdiff_t>(options.max_census_entries),
                    census.entries.end(), [&](const CensusEntry& a, const CensusEntry& b) { return distance(a) < distance(b); });
                census.omitted = census.entries.size() - options.max_census_entries;
                census.entries.resize(options.max_census_entries);
            }
            std::sort(census.entries.begin(), census.entries.end(),
                [](const CensusEntry& a, const CensusEntry& b) { return a.created != b.created ? a.created < b.created : a.pid < b.pid; });
            return census;
        }

        // ---------------------------------------------------------------
        // The pre-death ring and the parent-number watch. READ-ONLY like the census:
        // one Toolhelp snapshot per tick (snapshot_processes(false): pid, parent pid, exe name -- never a command line)
        // plus one start-token read per newly seen (pid, parent, image).
        // ---------------------------------------------------------------
        struct RingIdentity
        {
            long long pid = 0;
            long long parent_pid = 0;
            std::uint64_t created = 0; // 0 = unreadable
            std::string image;         // exe file name from the snapshot
            std::size_t first_sample = 0;
            std::size_t last_sample = 0;
        };

        class PreDeathRing
        {
        public:
            PreDeathRing(std::size_t max_samples, std::size_t max_identities, long long own_pid)
                : max_samples_(max_samples == 0 ? 1 : max_samples), max_identities_(max_identities), own_pid_(own_pid)
            {
            }

            // Folds one snapshot taken at `when` (start-token clock) in; evicts what fell out of the span.
            // `known_created` (optional): creation times already read for this snapshot, by pid.
            void fold(const std::vector<Platform::ProcessInfo>& snapshot, std::uint64_t when, const std::map<long long, std::uint64_t>* known_created = nullptr)
            {
                const std::size_t index = next_index_++;
                // Never earlier than the sample before: the death sample is folded after any tick that ran meanwhile on
                // the sampler thread and may carry a later stamp (seen: `seen=+0.028s..+0.018s`).
                if (!sample_times_.empty())
                {
                    when = std::max(when, sample_times_.back());
                }
                sample_times_.push_back(when);
                while (sample_times_.size() > max_samples_)
                {
                    sample_times_.pop_front();
                    ++first_index_;
                }
                std::map<CacheKey, std::uint64_t> cache; // rebuilt from this snapshot: bounded by the live process count
                for (const auto& process : snapshot)
                {
                    if (process.pid <= 0 || process.pid == own_pid_)
                    {
                        continue;
                    }
                    const CacheKey cache_key{process.pid, process.parent_pid, process.image};
                    std::uint64_t created = 0;
                    if (const auto known = created_of_.find(cache_key); known != created_of_.end())
                    {
                        created = known->second;
                    }
                    else if (known_created != nullptr && known_created->contains(process.pid))
                    {
                        created = known_created->at(process.pid);
                    }
                    else
                    {
                        // _of_any: a process that exited a moment ago but whose object still exists still answers.
                        created = Platform::start_token_of_any(process.pid).value_or(0);
                    }
                    cache.emplace(cache_key, created);
                    const IdentityKey key{process.pid, created, process.image};
                    if (const auto it = identities_.find(key); it != identities_.end())
                    {
                        it->second.last_sample = index;
                        it->second.parent_pid = process.parent_pid;
                        continue;
                    }
                    if (identities_.size() >= max_identities_)
                    {
                        ++dropped_;
                        continue;
                    }
                    RingIdentity identity;
                    identity.pid = process.pid;
                    identity.parent_pid = process.parent_pid;
                    identity.created = created;
                    identity.image = file_name_of(process.image);
                    identity.first_sample = index;
                    identity.last_sample = index;
                    identities_.emplace(key, std::move(identity));
                }
                created_of_ = std::move(cache);
                for (auto it = identities_.begin(); it != identities_.end();)
                {
                    it = it->second.last_sample < first_index_ ? identities_.erase(it) : std::next(it);
                }
            }

            // `cost` = the whole tick (snapshot + fold + parent check), `snapshot` = the Toolhelp snapshot alone.
            void record_cost(std::chrono::steady_clock::duration cost, std::chrono::steady_clock::duration snapshot)
            {
                const double ms = std::chrono::duration<double, std::milli>(cost).count();
                cost_sum_ms_ += ms;
                cost_max_ms_ = std::max(cost_max_ms_, ms);
                snapshot_sum_ms_ += std::chrono::duration<double, std::milli>(snapshot).count();
                ++cost_count_;
            }

            // The death block: a header, one `ring` line per identity (those that came or went inside the span first,
            // then the steady ones youngest first, at most max_entries; written oldest first), and an end line.
            [[nodiscard]] std::vector<std::string> death_block(const std::string& pid_text, std::uint64_t death, std::uint64_t units_per_ms,
                std::chrono::milliseconds interval, std::size_t max_entries, std::uint32_t witness_pid) const
            {
                const std::size_t last_index = next_index_ == 0 ? 0 : next_index_ - 1;
                std::vector<const RingIdentity*> churn;
                std::vector<const RingIdentity*> steady;
                for (const auto& entry : identities_)
                {
                    const RingIdentity& identity = entry.second;
                    if (identity.first_sample <= first_index_ && identity.last_sample >= last_index)
                    {
                        steady.push_back(&identity);
                    }
                    else
                    {
                        churn.push_back(&identity);
                    }
                }
                std::sort(churn.begin(), churn.end(), [](const RingIdentity* a, const RingIdentity* b) {
                    return a->last_sample != b->last_sample ? a->last_sample > b->last_sample : a->created > b->created;
                });
                std::sort(steady.begin(), steady.end(), [](const RingIdentity* a, const RingIdentity* b) { return a->created > b->created; });
                std::vector<const RingIdentity*> kept;
                for (const auto* list : {&churn, &steady})
                {
                    for (const auto* identity : *list)
                    {
                        if (kept.size() < max_entries)
                        {
                            kept.push_back(identity);
                        }
                    }
                }
                const std::size_t omitted = churn.size() + steady.size() - kept.size();
                std::sort(kept.begin(), kept.end(), [](const RingIdentity* a, const RingIdentity* b) {
                    return a->created != b->created ? a->created < b->created : a->pid < b->pid;
                });
                char cost[128];
                const double ticks = cost_count_ == 0 ? 1.0 : static_cast<double>(cost_count_);
                std::snprintf(cost, sizeof(cost), "sampleCostMsAvg=%.3f sampleCostMsMax=%.3f snapshotMsAvg=%.3f", cost_sum_ms_ / ticks, cost_max_ms_,
                    snapshot_sum_ms_ / ticks);
                const std::string first_dt = sample_times_.empty() ? std::string("unknown") : signed_seconds(sample_times_.front(), death, units_per_ms);
                // The last sample is the one taken at the death: a process that exited between the death and it is not
                // in the ring unless an earlier tick saw it.
                const std::string last_dt = sample_times_.empty() ? std::string("unknown") : signed_seconds(sample_times_.back(), death, units_per_ms);
                std::vector<std::string> block;
                block.reserve(kept.size() + 2);
                block.push_back("daemon-ended-ring pid=" + pid_text + " exitAt=" + token_text(death) + " samples=" + std::to_string(sample_times_.size())
                    + " from=" + first_dt + " lastSample=" + last_dt + " intervalMs=" + std::to_string(interval.count()) + " entries=" + std::to_string(kept.size())
                    + " churn=" + std::to_string(churn.size()) + " steady=" + std::to_string(steady.size()) + " omitted=" + std::to_string(omitted)
                    + " dropped=" + std::to_string(dropped_) + " " + cost + " witnessPid=" + std::to_string(witness_pid));
                for (const auto* identity : kept)
                {
                    const std::string dt = identity->created == 0 ? std::string("unknown") : signed_seconds(identity->created, death, units_per_ms);
                    // First seen in a sample that has left the ring (its index is below first_index_, and
                    // sample_time answers 0 for it: the VM's `seen=-13439755240.862s`, FILETIME 0). Its start is then
                    // "at or before the oldest sample held": `<=` and that sample's time.
                    const bool before_ring = identity->first_sample < first_index_;
                    const std::string first_seen = before_ring ? "<=" + first_dt : signed_seconds(sample_time(identity->first_sample), death, units_per_ms);
                    block.push_back("  ring pid=" + std::to_string(identity->pid) + " ppid=" + std::to_string(identity->parent_pid) + " created="
                        + token_text(identity->created) + " dt=" + dt + " seen=" + first_seen
                        + ".." + signed_seconds(sample_time(identity->last_sample), death, units_per_ms) + " image=" + identity->image);
                }
                block.push_back("daemon-ended-ring-end pid=" + pid_text);
                return block;
            }

        private:
            using CacheKey = std::tuple<long long, long long, std::string>;
            using IdentityKey = std::tuple<long long, std::uint64_t, std::string>;

            [[nodiscard]] std::uint64_t sample_time(std::size_t index) const
            {
                return index >= first_index_ && index - first_index_ < sample_times_.size() ? sample_times_[index - first_index_] : 0;
            }

            std::size_t max_samples_;
            std::size_t max_identities_;
            long long own_pid_;
            std::deque<std::uint64_t> sample_times_;
            std::size_t first_index_ = 0; // global index of sample_times_.front()
            std::size_t next_index_ = 0;
            std::map<IdentityKey, RingIdentity> identities_;
            std::map<CacheKey, std::uint64_t> created_of_;
            std::size_t dropped_ = 0;
            double cost_sum_ms_ = 0.0;
            double cost_max_ms_ = 0.0;
            double snapshot_sum_ms_ = 0.0;
            std::size_t cost_count_ = 0;
        };

        // Runs `tick` every `interval` on its own thread until stop() (or destruction); stop() wakes it at once and joins.
        // A tick that throws ends the ticking (the witness keeps watching).
        class Sampler
        {
        public:
            Sampler(std::function<void()> tick, std::chrono::milliseconds interval)
                : thread_([this, tick = std::move(tick), interval] {
                      std::unique_lock lock(mutex_);
                      auto next = std::chrono::steady_clock::now() + interval;
                      while (!wake_.wait_until(lock, next, [this] { return stopping_; }))
                      {
                          lock.unlock();
                          try
                          {
                              tick();
                          }
                          catch (...)
                          {
                              return;
                          }
                          lock.lock();
                          const auto now = std::chrono::steady_clock::now();
                          next += interval;
                          if (next <= now)
                          {
                              next = now + interval;
                          }
                      }
                  })
            {
            }
            Sampler(const Sampler&) = delete;
            Sampler& operator=(const Sampler&) = delete;
            ~Sampler() { stop(); }

            void stop()
            {
                {
                    const std::lock_guard lock(mutex_);
                    stopping_ = true;
                }
                wake_.notify_all();
                if (thread_.joinable())
                {
                    thread_.join();
                }
            }

        private:
            std::mutex mutex_;
            std::condition_variable wake_;
            bool stopping_ = false;
            std::thread thread_; // last: starts after the members it uses exist
        };

        // "<pid>:<exe>><ppid>:<exe>>...": the holder and its ancestors from `snapshot`, ending at the first parent that is
        // not listed (":dead"), listed but younger than its child (":stale" -- the real parent died and its number was
        // reused), pid 0/4 (":system"), or after 16 links ("...").
        [[nodiscard]] std::string ancestor_chain(long long pid, std::uint64_t created, const std::vector<Platform::ProcessInfo>& snapshot)
        {
            std::map<long long, const Platform::ProcessInfo*> by_pid;
            for (const auto& process : snapshot)
            {
                by_pid[process.pid] = &process;
            }
            const auto image_of = [&](long long p) {
                const auto it = by_pid.find(p);
                return it != by_pid.end() ? file_name_of(it->second->image) : std::string("unknown");
            };
            const auto self = by_pid.find(pid);
            std::string chain = std::to_string(pid) + ":" + image_of(pid);
            long long parent = self != by_pid.end() ? self->second->parent_pid : 0;
            std::uint64_t child_created = created;
            std::set<long long> visited{pid};
            for (int depth = 0;; ++depth)
            {
                if (depth >= 16)
                {
                    return chain + ">...";
                }
                if (parent == 0 || parent == 4)
                {
                    return chain + ">" + std::to_string(parent) + ":system";
                }
                const auto it = by_pid.find(parent);
                if (it == by_pid.end() || !visited.insert(parent).second)
                {
                    return chain + ">" + std::to_string(parent) + ":dead";
                }
                const std::uint64_t parent_created = Platform::start_token(parent).value_or(0);
                if (parent_created != 0 && child_created != 0 && parent_created > child_created)
                {
                    return chain + ">" + std::to_string(parent) + ":stale";
                }
                chain += ">" + std::to_string(parent) + ":" + image_of(parent);
                child_created = parent_created;
                parent = it->second->parent_pid;
            }
        }
    } // namespace

    std::vector<std::string> witness_child_args(std::uint32_t daemon_pid, std::uint64_t daemon_creation_time)
    {
        return {kWitnessFlag, std::to_string(daemon_pid), std::to_string(daemon_creation_time)};
    }

    bool parent_number_reused(std::uint64_t daemon_created, std::optional<std::uint64_t> parent_created, std::uint64_t holder_created)
    {
        if (holder_created == 0)
        {
            return false; // unreadable: nothing can be judged
        }
        if (parent_created)
        {
            return holder_created != *parent_created;
        }
        return holder_created > daemon_created;
    }

    std::optional<WitnessOptions> parse_witness_args(const std::vector<std::string>& rest, std::string& error)
    {
        error.clear();
        if (rest.size() != 2)
        {
            error = "expected exactly <daemonPid> <creationTime>";
            return std::nullopt;
        }
        if (!all_digits(rest[0]) || !all_digits(rest[1]))
        {
            error = "<daemonPid> and <creationTime> must be decimal numbers";
            return std::nullopt;
        }
        unsigned long long pid = 0;
        unsigned long long created = 0;
        const auto pid_result = std::from_chars(rest[0].data(), rest[0].data() + rest[0].size(), pid);
        const auto created_result = std::from_chars(rest[1].data(), rest[1].data() + rest[1].size(), created);
        if (pid_result.ec != std::errc{} || created_result.ec != std::errc{} || pid == 0 || pid > 0xFFFFFFFFull || created == 0)
        {
            error = "<daemonPid> must be 1..4294967295 and <creationTime> non-zero";
            return std::nullopt;
        }
        WitnessOptions options;
        options.daemon_pid = static_cast<std::uint32_t>(pid);
        options.daemon_creation_time = created;
        return options;
    }

    std::filesystem::path witness_record_path(const std::filesystem::path& home, std::uint32_t daemon_pid)
    {
        return home / ("daemon-witness-" + std::to_string(daemon_pid) + ".json");
    }

    bool write_witness_record(const std::filesystem::path& path, const WitnessRecord& record)
    {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        const nlohmann::json json{
            {"witnessPid", record.witness_pid},
            {"witnessStartToken", record.witness_start_token},
            {"daemonPid", record.daemon_pid},
            {"daemonCreationTime", record.daemon_creation_time},
            {"startedAt", record.started_at},
            {"log", record.log},
        };
        auto tmp = path;
        tmp += "." + std::to_string(record.witness_pid) + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                return false;
            }
            out << json.dump(2) << "\n";
            if (!out)
            {
                return false;
            }
        }
        std::filesystem::rename(tmp, path, ec);
        if (ec)
        {
            std::filesystem::remove(tmp, ec);
            return false;
        }
        return true;
    }

    std::optional<WitnessRecord> read_witness_record(const std::filesystem::path& path)
    {
        std::ifstream in(path, std::ios::binary);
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
        const auto number = [&](const char* key) -> std::optional<std::uint64_t> {
            const auto it = json.find(key);
            if (it == json.end() || !it->is_number_unsigned())
            {
                return std::nullopt;
            }
            return it->get<std::uint64_t>();
        };
        const auto witness_pid = number("witnessPid");
        const auto witness_token = number("witnessStartToken");
        const auto daemon_pid = number("daemonPid");
        const auto daemon_created = number("daemonCreationTime");
        if (!witness_pid || !witness_token || !daemon_pid || !daemon_created || *witness_pid > 0xFFFFFFFFull || *daemon_pid > 0xFFFFFFFFull)
        {
            return std::nullopt;
        }
        WitnessRecord record;
        record.witness_pid = static_cast<std::uint32_t>(*witness_pid);
        record.witness_start_token = *witness_token;
        record.daemon_pid = static_cast<std::uint32_t>(*daemon_pid);
        record.daemon_creation_time = *daemon_created;
        const auto text = [&](const char* key) {
            const auto it = json.find(key);
            return it != json.end() && it->is_string() ? it->get<std::string>() : std::string{};
        };
        record.started_at = text("startedAt");
        record.log = text("log");
        return record;
    }

    bool remove_witness_record_if_owned(const std::filesystem::path& path, std::uint32_t witness_pid, std::uint64_t witness_start_token)
    {
        const auto record = read_witness_record(path);
        if (!record || record->witness_pid != witness_pid || record->witness_start_token != witness_start_token)
        {
            return false;
        }
        std::error_code ec;
        return std::filesystem::remove(path, ec);
    }

    WitnessStatus daemon_witness_status(const std::filesystem::path& home)
    {
        WitnessStatus status;
        const auto daemon_path = record_path(ProcessKind::http_daemon, home);
        const auto daemon = read_daemon_record(daemon_path);
        if (!daemon)
        {
            status.reason = "no daemon record (" + utf8_string(daemon_path) + ")";
            return status;
        }
        status.daemon_pid = daemon->pid;
        status.daemon_port = daemon->port;
        status.daemon_detached = daemon->detached;
        if (!record_process_is_live(*daemon))
        {
            status.reason = "the daemon record names pid " + std::to_string(daemon->pid) + ", which is not running";
            return status;
        }
        status.daemon_live = true;
        const auto witness_path = witness_record_path(home, daemon->pid);
        const auto witness = read_witness_record(witness_path);
        if (!witness)
        {
            status.reason = "no witness record (" + utf8_string(witness_path) + ")";
            return status;
        }
        status.witness_pid = witness->witness_pid;
        status.witness_started_at = witness->started_at;
        status.witness_log = witness->log;
        if (witness->daemon_pid != daemon->pid || witness->daemon_creation_time != daemon->creation_time)
        {
            status.reason = "the witness record names an earlier process with the same pid (creation time differs)";
            return status;
        }
        if (witness->witness_pid == 0 || witness->witness_start_token == 0
            || !Platform::is_same_process_alive(static_cast<long long>(witness->witness_pid), witness->witness_start_token))
        {
            status.reason = "the witness (pid " + std::to_string(witness->witness_pid) + ") named by " + utf8_string(witness_path)
                + " is not running";
            return status;
        }
        status.witness_alive = true;
        return status;
    }

    int run_witness(const WitnessOptions& options)
    {
        const std::string pid_text = std::to_string(options.daemon_pid);
        const std::string expected_created = token_text(options.daemon_creation_time);
        const auto own_pid = static_cast<std::uint32_t>(Platform::current_pid());
        const std::uint64_t own_token = Platform::current_start_token();
        // First thing. The witness outlives the launcher (or relay) that started it,
        // exactly like the daemon; it holds that process's pid number so no stranger can become its parent.
        const ParentPin& parent_pin = pin_parent_process();
        const auto not_watching = [&](const std::string& reason) {
            witness_append(options.log_path, {"daemon-witness-not-watching pid=" + pid_text + " created=" + expected_created + " reason=" + reason
                                                 + " witnessPid=" + std::to_string(own_pid)});
            return 1;
        };

        // One witness per daemon (pid + creation time): a live witness whose record
        // names this same daemon already watches it, so this one exits and the death
        // is recorded once. (Two witnesses started in the same instant could both
        // pass this check; --detach starts exactly one.)
        std::filesystem::path record_file;
        if (!options.record_dir.empty())
        {
            record_file = witness_record_path(options.record_dir, options.daemon_pid);
            if (const auto existing = read_witness_record(record_file); existing && existing->daemon_pid == options.daemon_pid
                && existing->daemon_creation_time == options.daemon_creation_time
                && Platform::is_same_process_alive(static_cast<long long>(existing->witness_pid), existing->witness_start_token))
            {
                return not_watching("already-watched by=" + std::to_string(existing->witness_pid));
            }
        }

        // Read-only by construction: ProcessWatch can wait and read the exit code and
        // times, nothing else. Opened only for the same (pid, creation time).
        auto watch = Platform::ProcessWatch::open(static_cast<long long>(options.daemon_pid), options.daemon_creation_time);
        if (!watch)
        {
            switch (watch.error().kind)
            {
            case Platform::ProcessWatch::OpenError::Kind::unsupported:
                not_watching("witness not supported on this platform");
                return kExitUsage;
            case Platform::ProcessWatch::OpenError::Kind::mismatch:
                return not_watching("creation-time-mismatch actual=" + token_text(watch.error().actual_token));
            case Platform::ProcessWatch::OpenError::Kind::open_failed:
                break;
            }
            return not_watching("open-failed error=" + std::to_string(watch.error().os_error));
        }

        if (!record_file.empty())
        {
            WitnessRecord record;
            record.witness_pid = own_pid;
            record.witness_start_token = own_token;
            record.daemon_pid = options.daemon_pid;
            record.daemon_creation_time = options.daemon_creation_time;
            record.started_at = utc_stamp("%Y-%m-%dT%H:%M:%SZ");
            record.log = utf8_string(options.log_path);
            if (!write_witness_record(record_file, record))
            {
                std::cerr << (brand_command("--witness-daemon") + ": could not write ") << utf8_string(record_file) << " (" + brand_command("doctor") + " will not see this witness)"
                          << std::endl;
            }
        }
        // The first ring sample, and the daemon's parent pid number from it. The
        // parent's creation time is recorded only when the number's holder is no younger than the daemon (the parent
        // itself, alive or pinned); a younger holder is reported on the first tick.
        const std::uint64_t ring_units_per_ms = Platform::start_token_units_per_ms();
        const auto ring_interval = options.ring_interval.count() > 0 ? options.ring_interval : std::chrono::milliseconds(1000);
        PreDeathRing ring(static_cast<std::size_t>(std::max<long long>(1, options.ring_span.count() / ring_interval.count())),
            options.max_ring_identities, static_cast<long long>(own_pid));
        std::vector<Platform::ProcessInfo> snapshot = Platform::snapshot_processes(false);
        ring.fold(snapshot, Platform::now_as_start_token());
        long long daemon_parent = 0;
        for (const auto& process : snapshot)
        {
            if (process.pid == static_cast<long long>(options.daemon_pid))
            {
                daemon_parent = process.parent_pid;
                break;
            }
        }
        std::optional<std::uint64_t> daemon_parent_created;
        if (daemon_parent > 0)
        {
            if (const auto holder = Platform::start_token_of_any(daemon_parent); holder && *holder <= options.daemon_creation_time)
            {
                daemon_parent_created = *holder;
            }
        }
        const std::string parent_created_text = daemon_parent_created ? token_text(*daemon_parent_created) : std::string("unknown");
        std::set<std::uint64_t> reported_holders;
        // One read of the parent number; one line per holder that is not the parent.
        const auto check_parent_number = [&](const std::vector<Platform::ProcessInfo>& rows) {
            if (daemon_parent <= 0)
            {
                return;
            }
            const auto holder = Platform::start_token_of_any(daemon_parent);
            if (!holder || !parent_number_reused(options.daemon_creation_time, daemon_parent_created, *holder)
                || !reported_holders.insert(*holder).second)
            {
                return;
            }
            // `rows` was taken before the read above, so a holder born in between is not in it (seen under load: the
            // chain came out `<n>:unknown>0:system`). The chain therefore comes from a snapshot taken now -- one more
            // per holder, which is rare -- while the holder still answers with the same creation time; else from `rows`.
            std::vector<Platform::ProcessInfo> fresh = Platform::snapshot_processes(false);
            const bool fresh_has_holder = Platform::start_token_of_any(daemon_parent) == holder
                && std::any_of(fresh.begin(), fresh.end(), [&](const Platform::ProcessInfo& row) { return row.pid == daemon_parent; });
            const std::vector<Platform::ProcessInfo>& chain_rows = fresh_has_holder ? fresh : rows;
            std::string image = file_name_of(Platform::process_image_path(daemon_parent));
            if (image == "unknown")
            {
                for (const auto& row : chain_rows)
                {
                    if (row.pid == daemon_parent)
                    {
                        image = file_name_of(row.image);
                        break;
                    }
                }
            }
            witness_append(options.log_path, {"daemon-parent-pid-reused pid=" + std::to_string(daemon_parent) + " image=" + image + " created="
                                                 + token_text(*holder) + " chain=" + ancestor_chain(daemon_parent, *holder, chain_rows) + " daemonPid="
                                                 + pid_text + " parentCreated=" + parent_created_text + " witnessPid=" + std::to_string(own_pid)});
        };
        {
            const auto parent_pid = Platform::current_parent_pid().value_or(0);
            const std::string parent_image = parent_pid > 0 ? file_name_of(Platform::process_image_path(parent_pid)) : std::string("unknown");
            witness_append(options.log_path, {"daemon-witness-started pid=" + pid_text + " created=" + expected_created + " witnessPid="
                                                 + std::to_string(own_pid) + " parent=" + std::to_string(parent_pid) + " parentImage=" + parent_image
                                                 + " " + format_parent_pin(parent_pin) + " daemonParent=" + std::to_string(daemon_parent)
                                                 + " daemonParentCreated=" + parent_created_text});
        }
        check_parent_number(snapshot);
        // Lines appended from here on fall inside this daemon's watched
        // lifetime: a stop request among them means the death was asked for.
        const std::uintmax_t log_offset = file_size_or_zero(options.log_path);

        // The ticks run on their own thread, so this one waits on the daemon with no timeout and reacts to its death at
        // once, never behind a tick in progress. Until the sampler is joined only it touches `ring`, `snapshot` and
        // `reported_holders`.
        Sampler sampler([&] {
            try
            {
                const auto sample_start = std::chrono::steady_clock::now();
                snapshot = Platform::snapshot_processes(false);
                const auto snapshot_end = std::chrono::steady_clock::now();
                ring.fold(snapshot, Platform::now_as_start_token());
                check_parent_number(snapshot);
                ring.record_cost(std::chrono::steady_clock::now() - sample_start, snapshot_end - sample_start);
            }
            catch (const std::exception& error)
            {
                // The ticking ends here (the witness keeps watching the daemon): say so, or the ring and the
                // parent-number watch would go quiet without a trace.
                witness_append(options.log_path, {"daemon-witness-sampler-stopped pid=" + pid_text + " error=" + error.what() + " witnessPid="
                                                     + std::to_string(own_pid)});
                throw;
            }
        }, ring_interval);

        long long wait_error = 0;
        // This thread waits above normal priority (free while it waits), so the death sample below is not queued behind
        // the machine's normal-priority load: a process that has exited is gone from a snapshot even while a handle to
        // it is still open, so a killer that exits soon after the kill is in the ring only if this sample beats its exit.
        const auto raised_priority = Platform::raise_current_thread_priority();
        const auto exit = watch->wait_exit(wait_error);
        // The dt~0 sample, before anything else: a killer that ended the daemon may still be finishing. Its creation
        // times are read here too (start_token_of_any: an exited process object that still exists answers).
        std::vector<Platform::ProcessInfo> death_snapshot;
        std::map<long long, std::uint64_t> death_created;
        std::uint64_t death_sample_at = 0;
        if (exit)
        {
            death_snapshot = Platform::snapshot_processes(false);
            death_sample_at = Platform::now_as_start_token();
            for (const auto& process : death_snapshot)
            {
                if (process.pid > 0 && process.pid != static_cast<long long>(own_pid))
                {
                    death_created[process.pid] = Platform::start_token_of_any(process.pid).value_or(0);
                }
            }
        }
        if (raised_priority)
        {
            Platform::restore_current_thread_priority(*raised_priority);
        }
        sampler.stop();
        if (exit)
        {
            ring.fold(death_snapshot, death_sample_at, &death_created);
        }
        if (!exit)
        {
            const int code = not_watching("wait-failed error=" + std::to_string(wait_error));
            if (!record_file.empty())
            {
                remove_witness_record_if_owned(record_file, own_pid, own_token);
            }
            return code;
        }
        const bool death_from_os = exit->exit_token != 0;
        const std::uint64_t death = death_from_os ? exit->exit_token : Platform::now_as_start_token();
        char hex[16] = "unknown";
        if (exit->code)
        {
            std::snprintf(hex, sizeof(hex), "0x%08lX", *exit->code);
        }
        const bool stop_seen = stop_request_seen(options.log_path, log_offset, options.daemon_pid);
        // The verdict line goes out at once: the census below takes
        // census_window, and this line must not depend on the witness
        // surviving that long.
        witness_append(options.log_path,
            {"daemon-ended exitCode=" + (exit->code ? std::to_string(*exit->code) : std::string("unknown")) + " at " + token_text(death)
                + " pid=" + pid_text + " created=" + expected_created + " exitCodeHex=" + hex + " stopRequestSeen=" + (stop_seen ? "yes" : "no")
                + (death_from_os ? "" : " exitTimeSource=witness-clock") + " witnessPid=" + std::to_string(own_pid)});

        const std::uint64_t units_per_ms = ring_units_per_ms;
        // The ring before the census: the census takes census_window, and the ring must not depend on the witness
        // surviving that long either.
        witness_append(options.log_path, ring.death_block(pid_text, death, units_per_ms, ring_interval, options.max_ring_entries, own_pid));
        const Census census = take_census(options, death, units_per_ms);
        std::vector<std::string> block;
        block.reserve(census.entries.size() + 2);
        block.push_back("daemon-ended-census pid=" + pid_text + " exitAt=" + token_text(death) + " windowMs=-"
            + std::to_string(options.census_lookback.count()) + "..+" + std::to_string(options.census_window.count())
            + " entries=" + std::to_string(census.entries.size()) + " omitted=" + std::to_string(census.omitted) + " undated="
            + std::to_string(census.undated) + " snapshots=" + std::to_string(census.snapshots) + " witnessPid=" + std::to_string(own_pid));
        for (const auto& entry : census.entries)
        {
            block.push_back("  census pid=" + std::to_string(entry.pid) + " ppid=" + std::to_string(entry.parent_pid) + " created="
                + token_text(entry.created) + " dt=" + signed_seconds(entry.created, death, units_per_ms) + " parentImage=" + entry.parent_image
                + " image=" + entry.image);
        }
        block.push_back("daemon-ended-census-end pid=" + pid_text);
        witness_append(options.log_path, block);

        if (!record_file.empty())
        {
            remove_witness_record_if_owned(record_file, own_pid, own_token);
        }
        return 0;
    }

    int run_witness_command(const std::vector<std::string>& args)
    {
        std::string error;
        auto options = parse_witness_args(args, error);
        if (!options)
        {
            std::cerr << brand_command(std::string(kWitnessFlag) + ": ") << error << "\nusage: " + brand_command(std::string(kWitnessFlag) + " <daemonPid> <creationTime>") << std::endl;
            return kExitUsage;
        }
        options->log_path = daemon_control_log_path();
        options->record_dir = Orchestrator::kaarne_home_dir();
        // Test seam (not an operator knob): a shorter census window.
        if (const auto census_ms = brand_env("WITNESS_CENSUS_MS"); census_ms && all_digits(*census_ms) && census_ms->size() <= 5)
        {
            const int value = std::stoi(*census_ms);
            if (value >= 1 && value <= 30000)
            {
                options->census_window = std::chrono::milliseconds(value);
            }
        }
        return run_witness(*options);
    }

    // ---------------------------------------------------------------
    // See DaemonControl.hpp. The pure helpers are OS-neutral (tested everywhere);
    // the relay itself only has an effect on Windows (the POSIX arm has no job objects).
    // ---------------------------------------------------------------
    bool detach_relay_enabled()
    {
        const auto value = brand_env(kDetachRelayKnob);
        if (!value)
        {
            return true;
        }
        std::string lower = *value;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return !(lower == "0" || lower == "off" || lower == "false" || lower == "no");
    }

    namespace
    {
        [[nodiscard]] std::string upper_env_name(const std::string& name)
        {
            std::string upper = name;
            std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            return upper;
        }

        [[nodiscard]] bool relay_carries(const std::string& name)
        {
            const std::string upper = upper_env_name(name);
            const std::string mode_new = std::string("KAARNE_") + kDetachModeEnv;
            // The new spelling only; an old-spelled name is not carried to the daemon.
            const bool brand = upper.rfind("KAARNE_", 0) == 0;
            const bool root_deciding = upper == "USERPROFILE" || upper == "HOME" || upper == "APPDATA" || upper == "LOCALAPPDATA" || upper == "CLAUDE_PROJECT_DIR";
            return (brand || root_deciding) && upper != mode_new && !is_secret_env_name(name);
        }
    } // namespace

    std::vector<std::pair<std::string, std::string>> detach_relay_env_entries(
        const std::vector<std::pair<std::string, std::string>>& environment)
    {
        std::vector<std::pair<std::string, std::string>> kept;
        for (const auto& [name, value] : environment)
        {
            if (relay_carries(name))
            {
                kept.emplace_back(name, value);
            }
        }
        return kept;
    }

    std::vector<std::string> detach_relay_names_to_clear(const std::vector<std::string>& baseline_names,
        const std::vector<std::pair<std::string, std::string>>& carried)
    {
        std::vector<std::string> names;
        for (const auto& name : baseline_names)
        {
            const std::string upper = upper_env_name(name);
            const bool is_carried = std::any_of(carried.begin(), carried.end(), [&](const auto& entry) { return upper_env_name(entry.first) == upper; });
            if (relay_carries(name) && !is_carried)
            {
                names.push_back(name);
            }
        }
        return names;
    }

    bool same_data_root_path(const std::string& a, const std::string& b)
    {
        return Platform::same_image_path(
            utf8_string(path_from_utf8(a).lexically_normal()), utf8_string(path_from_utf8(b).lexically_normal()));
    }

    std::string detach_relay_root_mismatch(const DetachRelaySpec& spec, const std::string& data_root, const std::string& home)
    {
        std::string problem;
        if (!same_data_root_path(spec.expect_data_root, data_root))
        {
            problem = "the data root here is " + data_root + " but the launcher resolved " + spec.expect_data_root;
        }
        if (!same_data_root_path(spec.expect_home, home))
        {
            problem += (problem.empty() ? "" : "; ") + ("the home here is " + home + " but the launcher resolved " + spec.expect_home);
        }
        return problem;
    }

    std::optional<std::string> daemon_printed_data_root(const std::string& text)
    {
        // The last kDataRootMarker line, the one this build prints.
        const auto at = text.rfind(kDataRootMarker);
        if (at == std::string::npos)
        {
            return std::nullopt;
        }
        const auto start = at + kDataRootMarker.size();
        const auto end = text.find(" (source=", start);
        const auto line_end = text.find('\n', start);
        if (end == std::string::npos || (line_end != std::string::npos && line_end < end))
        {
            return std::nullopt;
        }
        return text.substr(start, end - start);
    }

    std::string detach_relay_spec_json(const DetachRelaySpec& spec)
    {
        nlohmann::json env = nlohmann::json::object();
        for (const auto& [name, value] : spec.env)
        {
            env[name] = value;
        }
        return nlohmann::json{
            {"env", std::move(env)},
            {"stdoutLog", utf8_string(spec.stdout_log)},
            {"mode", spec.mode},
            {"childArgs", spec.child_args},
            {"expectDataRoot", spec.expect_data_root},
            {"expectHome", spec.expect_home},
        }.dump();
    }

    std::optional<DetachRelaySpec> parse_detach_relay_spec(const std::string& text, std::string& error)
    {
        error.clear();
        const auto json = nlohmann::json::parse(text, nullptr, false);
        if (!json.is_object())
        {
            error = "the spec is not a JSON object";
            return std::nullopt;
        }
        DetachRelaySpec spec;
        const auto env = json.find("env");
        if (env != json.end() && env->is_object())
        {
            for (const auto& [name, value] : env->items())
            {
                if (!value.is_string())
                {
                    error = "environment entry " + name + " is not a string";
                    return std::nullopt;
                }
                spec.env.emplace_back(name, value.get<std::string>());
            }
        }
        const auto text_field = [&](const char* key) {
            const auto it = json.find(key);
            return it != json.end() && it->is_string() ? it->get<std::string>() : std::string();
        };
        spec.stdout_log = path_from_utf8(text_field("stdoutLog"));
        spec.mode = text_field("mode");
        spec.expect_data_root = text_field("expectDataRoot");
        spec.expect_home = text_field("expectHome");
        const auto args = json.find("childArgs");
        if (args != json.end() && args->is_array())
        {
            for (const auto& arg : *args)
            {
                if (!arg.is_string())
                {
                    error = "a childArgs entry is not a string";
                    return std::nullopt;
                }
                spec.child_args.push_back(arg.get<std::string>());
            }
        }
        if (spec.stdout_log.empty() || spec.mode.empty() || spec.child_args.empty() || spec.expect_data_root.empty() || spec.expect_home.empty())
        {
            error = "the spec needs stdoutLog, mode, a non-empty childArgs, expectDataRoot and expectHome";
            return std::nullopt;
        }
        return spec;
    }

    std::vector<std::string> detach_relay_command_args(const std::filesystem::path& spec_file, const std::filesystem::path& result_file)
    {
        return {kDetachRelayFlag, utf8_string(spec_file), utf8_string(result_file)};
    }

    std::optional<std::pair<std::filesystem::path, std::filesystem::path>> parse_detach_relay_args(
        const std::vector<std::string>& rest, std::string& error)
    {
        error.clear();
        if (rest.size() != 2 || rest[0].empty() || rest[1].empty())
        {
            error = "expected exactly <specFile> <resultFile>";
            return std::nullopt;
        }
        return std::make_pair(path_from_utf8(rest[0]), path_from_utf8(rest[1]));
    }

    int run_detach_relay_command(const std::vector<std::string>& args)
    {
        std::string error;
        const auto paths = parse_detach_relay_args(args, error);
        if (!paths)
        {
            std::cerr << brand_command(std::string(kDetachRelayFlag) + ": ") << error << std::endl;
            return kExitUsage;
        }
        const auto& [spec_file, result_file] = *paths;
        // The answer file: written whole, then renamed into place, so the launcher never reads half of it.
        const auto answer = [&](const nlohmann::json& body) {
            auto tmp = result_file;
            tmp += ".tmp";
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                out << body.dump();
            }
            std::error_code ec;
            std::filesystem::rename(tmp, result_file, ec);
            if (ec)
            {
                std::filesystem::remove(tmp, ec);
            }
        };
        // Read once, deleted at once: the spec (and the environment in it) never outlives this read.
        std::stringstream text;
        {
            std::ifstream in(spec_file, std::ios::binary);
            text << in.rdbuf();
        }
        {
            std::error_code ec;
            std::filesystem::remove(spec_file, ec);
        }
        const auto spec = parse_detach_relay_spec(text.str(), error);
        if (!spec)
        {
            answer({{"error", "the relay spec " + utf8_string(spec_file) + " is unusable: " + error}});
            return 1;
        }
        // The launcher's environment replaces the baseline's, so a variable only the baseline has (KAARNE_HOME
        // from the user's environment, say) cannot decide a root. The same filter again: the file is input.
        const auto carried = detach_relay_env_entries(spec->env);
        for (const auto& name : detach_relay_names_to_clear(Platform::startup_environment_names(), carried))
        {
            (void)Platform::unset_process_env(name);
        }
        Platform::set_environment_utf8(carried);
        // Nothing has been written and nothing started: if this environment does not give the launcher's roots, stop here.
        if (const auto problem = detach_relay_root_mismatch(*spec, resolve_data_root_from_env().dir, utf8_string(Orchestrator::kaarne_home_dir()));
            !problem.empty())
        {
            answer({{"error", "refused, a daemon started here would split from the launcher: " + problem}});
            return 1;
        }
        std::ostringstream err;
        const auto launched =
            launch_detached_child(spec->child_args, spec->stdout_log, std::string(), brand_command("--detach-relay"), "daemon", err, false, spec->mode);
        if (!launched)
        {
            answer({{"error", err.str().empty() ? std::string("the launch failed") : err.str()}});
            return 1;
        }
        answer({{"pid", launched->pid}});
        return 0;
    }

    // ---------------------------------------------------------------
    // See
    // DaemonControl.hpp. Called by main.cpp's run_http_daemon once the port is
    // bound: the http daemon only (a stdio session never reaches it).
    // ---------------------------------------------------------------
    namespace
    {
        // The value of " <key>=" in `line` up to the next space; empty when absent.
        [[nodiscard]] std::string field_of(std::string_view line, std::string_view key)
        {
            const std::string needle = " " + std::string(key) + "=";
            const auto at = line.find(needle);
            if (at == std::string_view::npos)
            {
                return {};
            }
            const auto begin = at + needle.size();
            const auto end = line.find(' ', begin);
            return std::string(line.substr(begin, end == std::string_view::npos ? std::string_view::npos : end - begin));
        }

        [[nodiscard]] std::optional<std::uint32_t> positive_pid(const std::string& text)
        {
            std::uint32_t value = 0;
            const char* first = text.data();
            const char* last = text.data() + text.size();
            const auto parsed = std::from_chars(first, last, value);
            if (text.empty() || parsed.ec != std::errc() || parsed.ptr != last || value == 0)
            {
                return std::nullopt;
            }
            return value;
        }

        [[nodiscard]] std::string iso_seconds(std::chrono::system_clock::time_point at)
        {
            const std::time_t seconds = std::chrono::system_clock::to_time_t(at);
            std::tm utc{};
            char out[32] = "unknown-time";
            if (Platform::utc_tm(seconds, utc))
            {
                std::strftime(out, sizeof(out), "%Y-%m-%dT%H:%M:%SZ", &utc);
            }
            return out;
        }
    } // namespace

    std::optional<UnexpectedDeath> last_unexpected_death(std::string_view log_text, std::uint32_t own_pid, std::string_view own_created)
    {
        // Every unexpected death in the log is owed to the user until a start reports it. The
        // earlier rule looked at the LAST daemon-ended line only (and at later witness starts), so a death stayed
        // unreported for good when a later daemon never reported it and ended on a stop request. The Inbox thread's
        // once-key already keeps a double report harmless, so a later witness start is no reason to stay silent.
        std::vector<UnexpectedDeath> owed; // in log order
        std::size_t begin = 0;
        while (begin < log_text.size())
        {
            auto end = log_text.find('\n', begin);
            if (end == std::string_view::npos)
            {
                end = log_text.size();
            }
            std::string_view line = log_text.substr(begin, end - begin);
            begin = end + 1;
            if (!line.empty() && line.back() == '\r')
            {
                line.remove_suffix(1);
            }
            if (const auto verdict = line.find(" daemon-ended exitCode="); verdict != std::string_view::npos)
            {
                const auto pid = positive_pid(field_of(line, "pid"));
                const auto at_pos = line.find(" at ", verdict);
                if (!pid || at_pos == std::string_view::npos)
                {
                    continue; // a torn line is no verdict
                }
                // Only an explicit "no" is unexpected; "yes" (a --stop / --restart) and anything unreadable are not.
                if (field_of(line, "stopRequestSeen") != "no")
                {
                    continue;
                }
                const auto died_begin = at_pos + 4;
                const auto died_end = line.find(' ', died_begin);
                UnexpectedDeath death;
                death.pid = *pid;
                death.created = field_of(line, "created");
                death.exit_code = field_of(line, "exitCode");
                death.exit_code_hex = field_of(line, "exitCodeHex");
                death.died_at = std::string(
                    line.substr(died_begin, died_end == std::string_view::npos ? std::string_view::npos : died_end - died_begin));
                if (death.exit_code.empty())
                {
                    death.exit_code = "unknown";
                }
                if (death.exit_code_hex.empty())
                {
                    death.exit_code_hex = "unknown";
                }
                // Never this very process (it cannot have ended while it runs: said, not assumed).
                if (death.pid == own_pid && !own_created.empty() && death.created == own_created)
                {
                    continue;
                }
                owed.push_back(std::move(death));
                continue;
            }
            if (!owed.empty() && line.find(" daemon-death-reported pid=") != std::string_view::npos)
            {
                // An earlier start already posted this death (the thread is the record; this line its trace): it and
                // every earlier death are covered, because the user was told. A failed post is tried again; a report
                // about a death that is not in the log covers nothing.
                const auto pid = positive_pid(field_of(line, "pid"));
                const std::string thread = field_of(line, "thread");
                if (pid && (thread == "new" || thread == "existing"))
                {
                    const std::string died_at = field_of(line, "diedAt");
                    for (std::size_t i = owed.size(); i-- > 0;)
                    {
                        if (owed[i].pid == *pid && owed[i].died_at == died_at)
                        {
                            owed.erase(owed.begin(), owed.begin() + static_cast<std::ptrdiff_t>(i) + 1);
                            break;
                        }
                    }
                }
            }
        }
        if (owed.empty())
        {
            return std::nullopt;
        }
        return std::move(owed.back());
    }

    std::optional<UnexpectedDeath> read_last_unexpected_death(
        const std::filesystem::path& log, std::uint32_t own_pid, std::string_view own_created, std::uintmax_t max_bytes)
    {
        std::ifstream in(log, std::ios::binary);
        if (!in)
        {
            return std::nullopt;
        }
        const std::uintmax_t size = file_size_or_zero(log);
        const bool partial = size > max_bytes;
        if (partial)
        {
            in.seekg(static_cast<std::streamoff>(size - max_bytes));
        }
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (partial)
        {
            const auto first_newline = text.find('\n');
            text.erase(0, first_newline == std::string::npos ? text.size() : first_newline + 1);
        }
        return last_unexpected_death(text, own_pid, own_created);
    }

    std::optional<long long> minutes_since(std::string_view iso_utc, std::chrono::system_clock::time_point now)
    {
        int year = 0;
        unsigned month = 0;
        unsigned day = 0;
        int hour = -1;
        int minute = -1;
        int second = -1;
        const std::string text(iso_utc);
        if (text.size() < 20 || text.back() != 'Z'
            || std::sscanf(text.c_str(), "%4d-%2u-%2uT%2d:%2d:%2d", &year, &month, &day, &hour, &minute, &second) != 6)
        {
            return std::nullopt;
        }
        const std::chrono::year_month_day date{std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}};
        if (!date.ok() || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 60)
        {
            return std::nullopt;
        }
        const auto at = std::chrono::sys_days{date} + std::chrono::hours{hour} + std::chrono::minutes{minute} + std::chrono::seconds{second};
        const auto now_seconds = std::chrono::floor<std::chrono::seconds>(now);
        if (at > now_seconds)
        {
            return std::nullopt;
        }
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::minutes>(now_seconds - at).count());
    }

    std::string unexpected_death_once_key(const UnexpectedDeath& death)
    {
        return "daemon-death|" + std::to_string(death.pid) + "|" + death.created + "|" + death.died_at;
    }

    std::string unexpected_death_notice(const UnexpectedDeath& death, std::chrono::system_clock::time_point now, std::uint32_t own_pid,
        int own_port, const std::string& log_path)
    {
        const auto minutes = minutes_since(death.died_at, now);
        const std::string exit = death.exit_code == "unknown" ? std::string("an exit code that could not be read")
                                                              : "exit code " + death.exit_code + " (" + death.exit_code_hex + ")";
        const std::string down = minutes ? std::to_string(*minutes) + (*minutes == 1 ? " minute" : " minutes") : std::string("an unknown time");
        return "The previous Kaarne daemon ended without a stop request: pid " + std::to_string(death.pid) + " ended with " + exit + " at "
            + death.died_at + ". The daemon was down for " + down + ", until this daemon (pid " + std::to_string(own_pid) + ", port "
            + std::to_string(own_port) + ") started at " + iso_seconds(now) + ". Source: the death witness's daemon-ended line in "
            + "daemon-control.log (" + log_path + "); the blocks after it list the processes around the death. "
            + "Nothing restarted it automatically.";
    }

    std::string start_token_text(std::uint64_t token)
    {
        return token_text(token);
    }

    std::filesystem::path control_log_path()
    {
        return daemon_control_log_path();
    }

    std::expected<bool, std::string> tell_owner_of_unexpected_death(Storage::Database& db, const UnexpectedDeath& death, const std::string& text)
    {
        const auto workspace_id = Mcp::default_workspace_id(db);
        if (!workspace_id)
        {
            return std::unexpected(std::string("no workspace to post into"));
        }
        auto told = Storage::tell_user_once(db, *workspace_id, 0, unexpected_death_once_key(death), "Daemon", text);
        if (!told)
        {
            return std::unexpected(told.error().message);
        }
        return *told;
    }

    std::string unexpected_death_reported_line(const UnexpectedDeath& death, const std::expected<bool, std::string>& told, std::uint32_t own_pid)
    {
        std::string line = "daemon-death-reported pid=" + std::to_string(death.pid) + " diedAt=" + death.died_at + " exitCode=" + death.exit_code
            + " thread=" + (told ? (*told ? "new" : "existing") : "failed") + " by=" + std::to_string(own_pid);
        if (!told)
        {
            std::string error = told.error();
            std::replace(error.begin(), error.end(), '\n', ' ');
            std::replace(error.begin(), error.end(), '\r', ' ');
            line += " error=" + error;
        }
        return line;
    }

    bool append_control_log_line(const std::filesystem::path& log, const std::string& line)
    {
        return append_text_atomically(log, utc_stamp_ms() + ' ' + line + '\n');
    }

    std::optional<DeathNotice> unexpected_death_notice_at_startup(const std::filesystem::path& log, std::uint32_t own_pid,
        std::uint64_t own_creation_time, int own_port, std::chrono::system_clock::time_point now)
    {
        const std::string own_created = own_creation_time != 0 ? token_text(own_creation_time) : std::string();
        auto death = read_last_unexpected_death(log, own_pid, own_created == "unknown" ? std::string() : own_created);
        if (!death)
        {
            return std::nullopt;
        }
        std::string text = unexpected_death_notice(*death, now, own_pid, own_port, utf8_string(log));
        return DeathNotice{.death = std::move(*death), .text = std::move(text)};
    }

    std::expected<bool, std::string> post_unexpected_death_notice(
        Storage::Database& db, const DeathNotice& notice, const std::filesystem::path& log, std::uint32_t own_pid)
    {
        auto told = tell_owner_of_unexpected_death(db, notice.death, notice.text);
        (void)append_control_log_line(log, unexpected_death_reported_line(notice.death, told, own_pid));
        return told;
    }
} // namespace kaarne::DaemonControl
