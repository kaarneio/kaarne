// SPDX-License-Identifier: AGPL-3.0-or-later
// `kaarne doctor` -- see Doctor.hpp for the contract (read-only, never prints a
// secret or a config value, stable check ids, exit 0/1/2).
//
// Every check reuses the resolver the daemon itself uses, so the doctor and
// the daemon cannot disagree about where things are: Platform::self_exe +
// platform_name (binaries), Mcp::resolve_web_root,
// Orchestrator::kaarne_home_dir / resolve_storage_config, resolve_database_path,
// Storage::schema_version vs kSchemaVersion, count_active_admins,
// list_workspaces / list_agent_profiles, the launch-brief lookup
// (LaunchBriefs.hpp), detect_setup_state + claudemd_section_version (the
// setup wizard's own detectors), list_endpoints / list_credentials_for_endpoint
// with Net.hpp's loopback rule, and the daemon record's port.

#include "kaarne/Doctor.hpp"
#include "kaarne/Brand.hpp"

#include "kaarne/ClaudeMdSection.hpp"
#include "kaarne/DaemonControl.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Mcp/Tools/LaunchBriefs.hpp"
#include "kaarne/Mcp/WebRoot.hpp"
#include "kaarne/Net.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Orchestrator/StorageOpen.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Platform/Environment.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/ProjectRoot.hpp"
#include "kaarne/RemoteAccess/Detect.hpp"
#include "kaarne/RemoteAccess/Status.hpp"
#include "kaarne/SetupWizard.hpp"
#include "kaarne/Storage/AgentProfileStore.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/CredentialStore.hpp"
#include "kaarne/Storage/DeviceTokenStore.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/DriverRegistry.hpp"
#include "kaarne/Storage/EndpointStore.hpp"
#include "kaarne/Storage/OrgChartStore.hpp"
#include "kaarne/Storage/PrincipalStore.hpp"
#include "kaarne/Storage/Schema.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"
#include "kaarne/Version.hpp"

// Same MSVC /W4 C4127 accommodation as every other httplib.h consumer.
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <exception>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

namespace kaarne
{
    namespace
    {
        constexpr int kDoctorJsonSchema = 1;
        constexpr int kDefaultDaemonPort = 8779;

        constexpr const char* kDoctorUsage =
            "usage: kaarne doctor [--json] [--port N] [--project-root DIR]\n"
            "\n"
            "Read-only report of this kaarne install: one ok/warn/FAIL/skip line per check\n"
            "(binaries, web root, KAARNE_HOME and config.json, database, daemon, admin\n"
            "principals, the project's .mcp.json / CLAUDE.md / hooks, profiles, briefs,\n"
            "endpoints). Nothing is created or changed; no token, credential or\n"
            "config value is printed.\n"
            "\n"
            "  --json              machine-readable report (schema 1)\n"
            "  --port N            the daemon port to probe (default: KAARNE_HTTP_PORT,\n"
            "                      else the running daemon's record, else 8779)\n"
            "  --project-root DIR  the project whose wiring is checked (default: cwd)\n"
            "\n"
            "Exit 0 when every check is ok or skipped, 1 when any check failed, 2 on a\n"
            "usage error.\n";

        [[nodiscard]] DoctorCheck ok(std::string id, std::string detail)
        {
            return DoctorCheck{.id = std::move(id), .status = "ok", .detail = std::move(detail), .fix = std::nullopt};
        }

        // A line that passes but whose text is a warning: never fails the report.
        [[nodiscard]] DoctorCheck warn(std::string id, std::string detail)
        {
            return DoctorCheck{.id = std::move(id), .status = "warn", .detail = std::move(detail), .fix = std::nullopt};
        }

        [[nodiscard]] DoctorCheck fail(std::string id, std::string detail, std::string fix)
        {
            return DoctorCheck{.id = std::move(id), .status = "fail", .detail = std::move(detail), .fix = std::move(fix)};
        }

        [[nodiscard]] DoctorCheck skip(std::string id, std::string detail)
        {
            return DoctorCheck{.id = std::move(id), .status = "skip", .detail = std::move(detail), .fix = std::nullopt};
        }

        [[nodiscard]] bool dir_exists(const std::filesystem::path& path)
        {
            std::error_code ec;
            return !path.empty() && std::filesystem::is_directory(path, ec) && !ec;
        }

        [[nodiscard]] bool file_exists(const std::filesystem::path& path)
        {
            std::error_code ec;
            return !path.empty() && std::filesystem::is_regular_file(path, ec) && !ec;
        }

        // nullopt when the file cannot be opened (missing / unreadable).
        [[nodiscard]] std::optional<std::string> read_file(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            return buffer.str();
        }

        [[nodiscard]] std::string join(const std::vector<std::string>& parts, const std::string& separator)
        {
            std::string out;
            for (std::size_t i = 0; i < parts.size(); ++i)
            {
                if (i > 0)
                {
                    out += separator;
                }
                out += parts[i];
            }
            return out;
        }

        [[nodiscard]] std::string start_daemon_fix(int port)
        {
            if (std::string_view(Platform::platform_name()) == "windows")
            {
                return "start it: kaarne --detach --port " + std::to_string(port);
            }
            return "start it: systemctl --user start kaarned (or KAARNE_HTTP_PORT=" + std::to_string(port) + " kaarne)";
        }

        // --- binaries --------------------------------------------------------------------------
        [[nodiscard]] DoctorCheck check_binaries(const DoctorOptions& options)
        {
            const std::string id = "binaries";
            if (options.exe_path.empty())
            {
                return fail(id, "cannot resolve this executable's own path", "run kaarne from its installed location");
            }
            const std::filesystem::path dir = options.exe_path.parent_path();
            const std::string ext = utf8_string(options.exe_path.extension()); // ".exe" on Windows, "" elsewhere
            const bool windows = std::string_view(Platform::platform_name()) == "windows";

            std::vector<std::string> names{utf8_string(options.exe_path.filename())};
            std::vector<std::string> missing;
            const auto require_file = [&](const std::string& name) {
                names.push_back(name);
                if (!file_exists(dir / path_from_utf8(name)))
                {
                    missing.push_back(name);
                }
            };
            if (!file_exists(dir / options.exe_path.filename()))
            {
                missing.push_back(names.front());
            }
            // One file per program (resolve_program_file knows the new name only); an
            // old-named file beside it does not count, and a missing program is listed by its one file name.
            std::vector<ProgramStems> programs{kIndexProgram};
            if (windows)
            {
                programs.push_back(kInterruptHelperProgram);
            }
            for (const ProgramStems& program : programs)
            {
                const ProgramFile file = resolve_program_file(dir, program, ext);
                if (file.exists())
                {
                    names.push_back(utf8_string(file.path.filename()));
                    continue;
                }
                const std::string file_name = std::string(program.stem) + ext;
                names.push_back(file_name);
                missing.push_back(file_name);
            }
            // The per-session host, resolved as a sibling of Kaarne on every OS. The name the daemon would run
            // (AgentHostClient's agent_host_exe_path_in): the new one only -- a folder holding just the old-named host file
            // has no host this build starts, so it is reported missing.
            require_file(std::string(Brand::kAgentHostBinaryName) + ext);
            if (!missing.empty())
            {
                return fail(id, "missing in " + utf8_string(dir) + ": " + join(missing, ", "),
                    "install " + join(names, ", ") + " side by side in one directory (the release archive layout)");
            }
            std::string detail = join(names, ", ") + " in " + utf8_string(dir);
            if (!windows)
            {
                detail += " (kaarne-interrupt-helper: n/a off Windows)";
            }
            return ok(id, detail);
        }

        // --- agent hosts -----------------------------------------------------------------------
        // A host is named by (pid, start token) -- the
        // daemon writes both to agent_session.host_pid / host_start_time -- so a row "backs" a live host only
        // when both match; a pid alone is never trusted.
        constexpr std::string_view kHostImageName = Brand::kAgentHostBinaryName;
        // /proc comm is cut at 15 characters
        constexpr std::string_view kHostImagePrefix = kHostImageName.substr(0, 15);
        constexpr std::size_t kListedNames = 5;

        [[nodiscard]] std::string lowered(std::string text)
        {
            std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        }

        [[nodiscard]] bool starts_with_ci(const std::string& text, std::string_view prefix)
        {
            return text.size() >= prefix.size() && lowered(text.substr(0, prefix.size())) == prefix;
        }

        [[nodiscard]] std::string file_name_of(const std::string& image)
        {
            const auto cut = image.find_last_of("/\\");
            return cut == std::string::npos ? image : image.substr(cut + 1);
        }

        // "a, b, c (+2 more)" -- never an unbounded line.
        [[nodiscard]] std::string listed(const std::vector<std::string>& names)
        {
            const std::vector<std::string> head(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(std::min(names.size(), kListedNames)));
            std::string out = join(head, ", ");
            if (names.size() > head.size())
            {
                out += " (+" + std::to_string(names.size() - head.size()) + " more)";
            }
            return out;
        }

        // The live table, narrowed to host-looking images; the full path and start token are read per match.
        [[nodiscard]] std::vector<DoctorHostProcess> live_host_processes()
        {
            std::vector<DoctorHostProcess> found;
            for (const auto& info : Platform::snapshot_processes(false))
            {
                const std::string image_name = file_name_of(info.image);
                if (!starts_with_ci(image_name, kHostImagePrefix))
                {
                    continue;
                }
                DoctorHostProcess host;
                host.pid = info.pid;
                host.image_path = Platform::process_image_path(info.pid);
                const auto token = Platform::start_token(info.pid);
                if (host.image_path.empty() || !token)
                {
                    continue; // gone, or not ours to read: never judged
                }
                host.start_token = *token;
                found.push_back(std::move(host));
            }
            return found;
        }

        // A spool file's session id: "<sid>.<base>.out", "<sid>.idx", "<sid>.err.idx" -> up to the first '.';
        // "<sid>-<16 hex>.sock" -> without the nonce. "<sid>.host.log" is the host's retained lifecycle log
        // (kept after a clean exit on purpose) and belongs to no live state: nullopt.
        [[nodiscard]] std::optional<std::string> spool_file_session(const std::string& name)
        {
            const auto dot = name.find('.');
            if (dot == std::string::npos || dot == 0)
            {
                return std::nullopt;
            }
            const std::string rest = name.substr(dot);
            if (rest == ".host.log")
            {
                return std::nullopt;
            }
            std::string sid = name.substr(0, dot);
            if (rest == ".sock")
            {
                const auto dash = sid.find_last_of('-');
                if (dash != std::string::npos && dash > 0 && sid.size() - dash - 1 == 16)
                {
                    sid.resize(dash);
                }
            }
            return sid;
        }

        [[nodiscard]] DoctorCheck check_agent_hosts(const DoctorOptions& options, std::optional<Storage::Database>& db, const std::string& unavailable)
        {
            const std::string id = "agent_hosts";
            if (!db)
            {
                return skip(id, "not checked: " + unavailable);
            }
            const auto rows = Storage::list_agent_session_host_identities(*db);
            if (!rows)
            {
                return fail(id, "cannot read the agent hosts of the sessions: " + rows.error().message, "check the database (kaarne storage check)");
            }
            std::set<std::string> running_sessions;
            for (const auto& row : *rows)
            {
                if (row.status == "running")
                {
                    running_sessions.insert(row.session_id);
                }
            }

            const std::vector<DoctorHostProcess> processes = options.host_processes ? options.host_processes() : live_host_processes();

            // This install's host images: the host [.exe] and every <host>*.old-* beside the binary.
            const std::filesystem::path dir = options.exe_path.parent_path();
            const std::string ext = utf8_string(options.exe_path.extension());
            const std::string main_image = std::string(kHostImageName) + ext;
            std::vector<std::string> old_images; // file names
            std::error_code ec;
            for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
            {
                const std::string name = utf8_string(it->path().filename());
                if (starts_with_ci(name, kHostImageName) && name.find(".old-") != std::string::npos &&
                    file_exists(it->path()))
                {
                    old_images.push_back(name);
                }
            }
            std::sort(old_images.begin(), old_images.end());
            const auto is_install_image = [&](const std::string& image_path) {
                if (Platform::same_image_path(image_path, utf8_string(dir / path_from_utf8(main_image))))
                {
                    return true;
                }
                return std::any_of(old_images.begin(), old_images.end(),
                    [&](const std::string& old) { return Platform::same_image_path(image_path, utf8_string(dir / path_from_utf8(old))); });
            };

            // Hosts alive and backed by a running row.
            std::size_t backed = 0;
            std::vector<std::string> orphan_hosts;
            std::set<std::string> images_in_use; // lower-cased file names of this install's images some live host runs
            for (const auto& host : processes)
            {
                const bool backing_row = std::any_of(rows->begin(), rows->end(), [&](const Storage::AgentSessionHostIdentity& row) {
                    return row.status == "running" && row.host_pid == host.pid
                        && (!row.host_start_time || static_cast<unsigned long long>(*row.host_start_time) == host.start_token);
                });
                if (backing_row)
                {
                    ++backed;
                }
                if (!is_install_image(host.image_path))
                {
                    continue; // another install's host (or a lookalike name): not this install's to judge
                }
                images_in_use.insert(lowered(file_name_of(host.image_path)));
                if (!backing_row)
                {
                    orphan_hosts.push_back("pid " + std::to_string(host.pid) + " (" + file_name_of(host.image_path) + ")");
                }
            }

            // Spool files no running row owns.
            const std::filesystem::path spool_dir = options.home_dir / "agent-spool";
            std::vector<std::string> orphan_spool;
            for (std::filesystem::directory_iterator it(spool_dir, ec), end; !ec && it != end; it.increment(ec))
            {
                std::error_code file_ec;
                if (!it->is_regular_file(file_ec) || file_ec)
                {
                    continue;
                }
                const std::string name = utf8_string(it->path().filename());
                const auto sid = spool_file_session(name);
                if (sid && !running_sessions.contains(*sid))
                {
                    orphan_spool.push_back(name);
                }
            }
            std::sort(orphan_spool.begin(), orphan_spool.end());

            // Renamed-away images (scripts/dev/deploy-build.bat renames a running host's image, then copies) that no live host runs.
            std::vector<std::string> stale_images;
            for (const auto& old : old_images)
            {
                if (!images_in_use.contains(lowered(old)))
                {
                    stale_images.push_back(old);
                }
            }

            std::string stale_note;
            if (!stale_images.empty())
            {
                stale_note = "; " + std::to_string(stale_images.size()) + " stale image(s) no running host uses, safe to delete from " + utf8_string(dir) + ": " + listed(stale_images);
            }
            if (orphan_hosts.empty() && orphan_spool.empty())
            {
                return ok(id, std::to_string(backed) + " host(s) running, each backed by a running session row; no orphan hosts, no orphan spool files" +
                                  (stale_images.empty() ? std::string("; no stale .old-* images") : stale_note));
            }

            std::vector<std::string> parts;
            std::vector<std::string> fixes;
            if (!orphan_hosts.empty())
            {
                parts.push_back(std::to_string(orphan_hosts.size()) + " orphan host(s) (alive, no running session row): " + listed(orphan_hosts));
                fixes.push_back("confirm each orphan host is not wanted (kaarne orchestrator processes), then stop that exact PID (never by image name)");
            }
            if (!orphan_spool.empty())
            {
                parts.push_back(std::to_string(orphan_spool.size()) + " orphan spool file(s) in " + utf8_string(spool_dir) + " (no running session row): " + listed(orphan_spool));
                fixes.push_back("delete the listed files from " + utf8_string(spool_dir) + " once no host serves them");
            }
            return fail(id, join(parts, "; ") + stale_note, join(fixes, "; "));
        }


        // --- web root --------------------------------------------------------------------------
        [[nodiscard]] DoctorCheck check_web_root(const DoctorOptions& options)
        {
            const std::string id = "web_root";
            const auto resolution = Mcp::resolve_web_root(options.web_root_env, options.project_root / "web", options.exe_path);
            if (resolution.found)
            {
                return ok(id, resolution.path + " (from " + Mcp::web_root_source_name(resolution.source) + ")");
            }
            return fail(id, resolution.log_line.empty() ? "no web/ directory found" : resolution.log_line,
                "install web/ beside the executable, or set KAARNE_WEB_ROOT to the dashboard directory");
        }

        // --- home + config ---------------------------------------------------------------------
        [[nodiscard]] DoctorCheck check_home(const DoctorOptions& options)
        {
            const std::string id = "home";
            const std::string where = utf8_string(options.home_dir) + " (from " + (options.home_source == "env" ? "KAARNE_HOME" : "the default ~/.kaarne") + ")";
            if (dir_exists(options.home_dir))
            {
                return ok(id, where);
            }
            return fail(id, "missing: " + where, "run kaarne setup, or point KAARNE_HOME at this instance's home directory");
        }

        [[nodiscard]] DoctorCheck check_config(const DoctorOptions& options)
        {
            const std::string id = "config";
            if (!dir_exists(options.home_dir))
            {
                return skip(id, "no home directory, so no config.json");
            }
            const std::filesystem::path path = options.home_dir / "config.json";
            if (!file_exists(path))
            {
                return skip(id, "no config.json in " + utf8_string(options.home_dir) + " (every setting at its default)");
            }
            const auto content = read_file(path);
            if (!content)
            {
                return fail(id, utf8_string(path) + " is not readable", "fix the file's permissions");
            }
            // Values are never printed -- only the parse outcome and the top-level key names.
            const auto parsed = nlohmann::json::parse(*content, nullptr, false);
            if (parsed.is_discarded())
            {
                return fail(id, utf8_string(path) + " is not valid JSON", "repair config.json (or move it aside to fall back to the defaults)");
            }
            if (!parsed.is_object())
            {
                return fail(id, utf8_string(path) + " is not a JSON object", "repair config.json (or move it aside to fall back to the defaults)");
            }
            std::vector<std::string> keys;
            for (const auto& [key, value] : parsed.items())
            {
                (void)value;
                keys.push_back(key);
            }
            std::sort(keys.begin(), keys.end());
            return ok(id, utf8_string(path) + " readable; keys: " + (keys.empty() ? std::string("(none)") : join(keys, ", ")));
        }

        // --- database --------------------------------------------------------------------------
        // `db` is left holding the open read-only connection only when the schema matches this
        // binary's, so the checks that read rows never run against a schema they do not know.
        // The database check for a server backend (Postgres). The server is opened as a READER (the
        // driver never creates the schema for one) and everything reported comes from Connection::storage_facts() and
        // Storage::schema_version. A failed open is bounded by the driver's connect timeout. The target is shown only
        // through storage_target_for_log: never user-info, query or password.
        [[nodiscard]] DoctorCheck check_server_database(const DoctorOptions& options, std::optional<Storage::Database>& db, std::string& unavailable)
        {
            const std::string id = "database";
            const Storage::StorageConfig& config = *options.server_storage;
            const std::string where = config.backend + " " + Storage::storage_target_for_log(config) + " schema \"" + config.schema + "\"";
            const std::string fix_config = "check storage.dsn / storage.schema (kaarne --set-storage) and that the server is running and accepts this machine";
            if (config.target.empty())
            {
                unavailable = "the storage backend has no DSN configured";
                return fail(id, config.backend + ": no storage.dsn is configured", "set it with kaarne --set-storage " + config.backend + " --dsn <dsn>");
            }
            auto opened = options.open_server_storage ? options.open_server_storage(config) : Storage::open_storage(config, Storage::ConnectionRole::Reader);
            if (!opened)
            {
                unavailable = "the database server could not be reached";
                return fail(id, where + ": not reachable: " + opened.error().message, fix_config);
            }
            const auto facts = opened->connection().storage_facts();
            if (!facts)
            {
                unavailable = "the database server's facts could not be read";
                return fail(id, where + ": reachable, but its facts could not be read: " + facts.error().message, fix_config);
            }
            const std::string server_version = facts->server_version ? *facts->server_version : std::string("unknown");
            const auto version = Storage::schema_version(*opened);
            if (!version)
            {
                unavailable = "the database schema could not be read";
                return fail(id,
                    where + ": reachable (server " + server_version + "), but the schema version cannot be read (is this a kaarne schema?): " + version.error().message,
                    "start the daemon once with this storage config (it creates and migrates the schema), or point storage.schema at the kaarne schema");
            }
            const std::string expected = "v" + std::to_string(Storage::kSchemaVersion);
            if (*version < Storage::kSchemaVersion)
            {
                unavailable = "the database schema is older than this binary's";
                return fail(id, where + ": reachable (server " + server_version + "), schema v" + std::to_string(*version) + ", this binary expects " + expected,
                    "start the daemon with this binary -- it migrates on start (kaarne --backup first)");
            }
            if (*version > Storage::kSchemaVersion)
            {
                unavailable = "the database schema is newer than this binary's";
                return fail(id, where + ": reachable (server " + server_version + "), schema v" + std::to_string(*version) + " is newer than this binary's " + expected,
                    "upgrade kaarne to the build that wrote this database");
            }
            // The WAL posture is the server's own: wal_level and synchronous_commit say how a crash is survived. An
            // empty field is a probe the role was refused (privileges), said so rather than guessed.
            std::string wal = "WAL posture not reported by this backend";
            bool standby = false;
            if (facts->postgres)
            {
                const auto& pg = *facts->postgres;
                wal = "WAL wal_level=" + pg.wal_level.value_or("unknown") + ", synchronous_commit=" + pg.synchronous_commit.value_or("unknown");
                standby = pg.in_recovery.value_or(false);
            }
            const std::string detail = where + ": reachable, server " + server_version + ", schema " + expected + " (opened read-only), " + wal;
            db.emplace(std::move(*opened));
            if (standby)
            {
                unavailable = "the database server is a standby";
                return fail(id, detail + "; the server is in recovery (a standby): writes fail", "point storage.dsn at the primary");
            }
            return ok(id, detail);
        }

        [[nodiscard]] DoctorCheck check_database(const DoctorOptions& options, std::optional<Storage::Database>& db, std::string& unavailable)
        {
            const std::string id = "database";
            if (options.storage_refusal)
            {
                unavailable = "the storage backend is not usable by this build";
                return fail(id, *options.storage_refusal, "kaarne --set-storage sqlite");
            }
            if (options.server_storage)
            {
                return check_server_database(options, db, unavailable);
            }
            const std::filesystem::path path = path_from_utf8(options.database_path);
            // The path with where it came from, the way the home line shows its own.
            const std::string where = options.database_path + (options.database_source.empty() ? "" : " (from " + options.database_source + ")");
            if (!file_exists(path))
            {
                unavailable = "the database does not exist yet";
                return fail(id, "missing: " + where,
                    "start the daemon once from the project (it creates the database), or set KAARNE_REPO_ROOT to the repo whose .kaarne/kaarne.db you mean");
            }
            auto opened = Storage::Database::open_read_only(options.database_path);
            if (!opened)
            {
                unavailable = "the database could not be opened";
                return fail(id, "cannot open " + where + ": " + opened.error().message, "check the file's permissions and that it is a kaarne database");
            }
            const auto version = Storage::schema_version(*opened);
            if (!version)
            {
                unavailable = "the database schema could not be read";
                return fail(id, where + ": cannot read the schema version (is this a kaarne database?): " + version.error().message,
                    "point KAARNE_REPO_ROOT at the repo whose .kaarne/kaarne.db is the kaarne database");
            }
            const std::string expected = "v" + std::to_string(Storage::kSchemaVersion);
            if (*version < Storage::kSchemaVersion)
            {
                unavailable = "the database schema is older than this binary's";
                return fail(id, where + ": schema v" + std::to_string(*version) + ", this binary expects " + expected,
                    "start the daemon with this binary -- it migrates on start (kaarne --backup first)");
            }
            if (*version > Storage::kSchemaVersion)
            {
                unavailable = "the database schema is newer than this binary's";
                return fail(id, where + ": schema v" + std::to_string(*version) + " is newer than this binary's " + expected,
                    "upgrade kaarne to the build that wrote this database");
            }
            db.emplace(std::move(*opened));
            return ok(id, options.database_source.empty() ? options.database_path + " (schema " + expected + ", opened read-only)"
                                                          : options.database_path + " (from " + options.database_source + "; schema " + expected + ", opened read-only)");
        }

        // --- daemon ----------------------------------------------------------------------------
        [[nodiscard]] DoctorCheck check_daemon(const DoctorOptions& options)
        {
            const std::string id = "daemon";
            const std::string where = options.daemon_host + ":" + std::to_string(options.daemon_port) + " (port from " + options.port_source + ")";
            const std::string url = "http://" + options.daemon_host + ":" + std::to_string(options.daemon_port);
            httplib::Client client(url);
            if (!client.is_valid())
            {
                return fail(id, "cannot probe " + where, "pass --port with the daemon's port");
            }
            client.set_connection_timeout(options.http_timeout_seconds);
            client.set_read_timeout(options.http_timeout_seconds);
            client.set_write_timeout(options.http_timeout_seconds);
            client.set_keep_alive(false);
            // GET /api/version: the daemon's public, token-free identity route (/api/status is
            // behind a bearer token, and the doctor holds none).
            const auto res = client.Get("/api/version");
            if (!res)
            {
                return fail(id, "not running on " + where, start_daemon_fix(options.daemon_port));
            }
            const auto body = nlohmann::json::parse(res->body, nullptr, false);
            if (res->status != 200 || body.is_discarded() || !body.is_object() || !body.contains("version") || !body.at("version").is_string())
            {
                return fail(id, "something answered on " + where + " but not as a kaarne daemon (HTTP " + std::to_string(res->status) + ")",
                    "stop whatever holds the port, or pass --port with the daemon's port");
            }
            const std::string version = body.at("version").get<std::string>();
            std::string identity = "version " + version;
            if (body.contains("pid") && body.at("pid").is_number_integer())
            {
                identity += ", pid " + std::to_string(body.at("pid").get<long long>());
            }
            if (version != std::string(kVersion))
            {
                return fail(id, "running on " + where + " as " + identity + "; this binary is " + std::string(kVersion),
                    "restart it with this binary: kaarne --restart --port " + std::to_string(options.daemon_port));
            }
            if (body.contains("schemaVersion") && body.at("schemaVersion").is_number_integer() && body.at("schemaVersion").get<int>() != Storage::kSchemaVersion)
            {
                return fail(id,
                    "running on " + where + " as " + identity + " but schema v" + std::to_string(body.at("schemaVersion").get<int>()) + "; this binary expects v" +
                        std::to_string(Storage::kSchemaVersion),
                    "restart it with this binary: kaarne --restart --port " + std::to_string(options.daemon_port));
            }
            return ok(id, "running on " + where + ", " + identity);
        }

        // --- daemon_job --------------------------------------
        // The live daemon as seen over GET /api/version: `job` is the daemon's own measurement (IsProcessInJob +
        // QueryInformationJobObject on its own handle). An older daemon without it is measured from outside: job
        // membership only -- the limits of ANOTHER process's job are not readable.
        [[nodiscard]] DaemonJobReading probe_live_daemon_job(const DoctorOptions& options)
        {
            DaemonJobReading reading;
            httplib::Client client("http://" + options.daemon_host + ":" + std::to_string(options.daemon_port));
            if (!client.is_valid())
            {
                return reading;
            }
            client.set_connection_timeout(options.http_timeout_seconds);
            client.set_read_timeout(options.http_timeout_seconds);
            client.set_write_timeout(options.http_timeout_seconds);
            client.set_keep_alive(false);
            const auto res = client.Get("/api/version");
            if (!res || res->status != 200)
            {
                return reading;
            }
            const auto body = nlohmann::json::parse(res->body, nullptr, false);
            if (body.is_discarded() || !body.is_object() || !body.contains("pid") || !body.at("pid").is_number_integer())
            {
                return reading;
            }
            reading.running = true;
            reading.pid = body.at("pid").get<long long>();
            if (body.contains("job"))
            {
                if (auto facts = daemon_job_from_json(body.at("job")))
                {
                    reading.facts = std::move(*facts);
                    reading.facts_from_daemon = true;
                    return reading;
                }
            }
            const Platform::JobMembership membership = Platform::query_job_membership(reading.pid);
            reading.facts.probed = membership.queried;
            reading.facts.in_job = membership.in_job;
            if (const auto parent = Platform::query_process(reading.pid, false))
            {
                reading.facts.parent_pid = parent->parent_pid;
            }
            return reading;
        }

        // The live daemon's /api/version reading, taken at most once per report: daemon_job and daemon_parent both use it
        // (a second GET costs seconds when nothing listens on the port).
        using LiveDaemonJob = std::function<const DaemonJobReading&()>;

        [[nodiscard]] DoctorCheck check_daemon_job(const DoctorOptions& options, const LiveDaemonJob& live)
        {
            const std::string id = "daemon_job";
            const DaemonJobReading reading = options.daemon_job_probe ? options.daemon_job_probe() : live();
            if (!reading.running)
            {
                return skip(id, "no daemon answering on " + options.daemon_host + ":" + std::to_string(options.daemon_port));
            }
            const std::string where = "pid " + std::to_string(reading.pid) + ": " + format_job_fields(reading.facts) +
                (reading.facts_from_daemon ? "" : " (measured from outside: job limits not readable)");
            const DaemonJobFacts& facts = reading.facts;
            if (!facts.probed)
            {
                return fail(id, "the daemon's job membership could not be read -- " + where,
                    "run kaarne doctor from the same user as the daemon, or restart the daemon with this binary");
            }
            if (!facts.in_job)
            {
                return ok(id, where);
            }
            if (!facts.limit_flags)
            {
                return fail(id, "the daemon sits in a job object whose limits cannot be read, so it may die when the job's owner closes it -- " + where,
                    "restart the daemon with this binary (it reports its own limits), outside the job that launched it");
            }
            if ((*facts.limit_flags & kJobLimitKillOnJobClose) != 0)
            {
                return fail(id, "the daemon sits in a job object with KILL_ON_JOB_CLOSE: whoever launched it can end it by closing the job -- " + where,
                    "start the daemon outside that job (a detached launch from an interactive shell, not from a job-owning harness)");
            }
            // A job that refuses breakaway but does not kill on
            // close is not red, yet the line must say so: status warn. KILL_ON_JOB_CLOSE
            // failed above, so this is the non-kill case only.
            if (const auto warning = job_escape_warning(facts))
            {
                return warn(id, *warning + " -- " + where);
            }
            return ok(id, "the daemon sits in a job object that does not kill it on close -- " + where);
        }

        // --- daemon_parent --------------------------------------
        // The daemon's own word (parentPinned on /api/version; an older daemon gives only its parent pid) and an outside
        // look: the daemon's creation time and whatever process object has its parent pid number now. The judgement is
        // Mcp/DaemonJobTrace's parent_pin_verdict; it words `parentPinned=...` with the startup line's own formatter.
        [[nodiscard]] DaemonParentReading probe_live_daemon_parent(const DaemonJobReading& job)
        {
            DaemonParentReading reading;
            if (!job.running)
            {
                return reading;
            }
            reading.running = true;
            reading.pid = job.pid;
            reading.facts = job.facts;
            reading.daemon_created = Platform::start_token_of_any(job.pid).value_or(0);
            if (reading.facts.parent_pid && *reading.facts.parent_pid > 0)
            {
                reading.holder = read_pid_holder(*reading.facts.parent_pid);
            }
            return reading;
        }

        [[nodiscard]] DoctorCheck check_daemon_parent(const DoctorOptions& options, const LiveDaemonJob& live)
        {
            const std::string id = "daemon_parent";
            const DaemonParentReading reading = options.daemon_parent_probe ? options.daemon_parent_probe() : probe_live_daemon_parent(live());
            if (!reading.running)
            {
                return skip(id, "no daemon answering on " + options.daemon_host + ":" + std::to_string(options.daemon_port));
            }
            const ParentPinVerdict verdict = parent_pin_verdict(reading.facts, reading.pid, reading.daemon_created, reading.holder);
            if (verdict.ok)
            {
                return ok(id, verdict.detail);
            }
            return fail(id, verdict.detail, "kaarne --restart --port " + std::to_string(options.daemon_port) + " -- " + verdict.fix);
        }

        // --- daemon_witness -------------------------------
        // Is a death witness alive for the daemon the home's record names? Identity only: the witness record must
        // name the daemon's pid + creation time, and the witness must be alive by its own pid + start token.
        [[nodiscard]] DoctorCheck check_daemon_witness(const DoctorOptions& options)
        {
            const std::string id = "daemon_witness";
            const DaemonControl::WitnessStatus status =
                options.daemon_witness_probe ? options.daemon_witness_probe() : DaemonControl::daemon_witness_status(options.home_dir);
            if (!status.daemon_live)
            {
                return skip(id, "no running daemon recorded in this home -- " + status.reason);
            }
            const std::string daemon = "daemon pid " + std::to_string(status.daemon_pid) + " (port " + std::to_string(status.daemon_port) + ")";
            if (status.witness_alive)
            {
                return ok(id, "witness pid " + std::to_string(status.witness_pid) + " is alive for " + daemon
                        + (status.witness_started_at.empty() ? std::string() : ", watching since " + status.witness_started_at)
                        + (status.witness_log.empty() ? std::string() : "; it records the daemon's end in " + status.witness_log));
            }
            if (!status.daemon_detached)
            {
                return skip(id, daemon + " runs in the foreground; only `kaarne --detach` starts a death witness");
            }
            return fail(id, "no death witness is alive for " + daemon + ", so if it dies its end goes unrecorded -- " + status.reason,
                "restart the daemon with this binary's `kaarne --restart --port " + std::to_string(status.daemon_port)
                    + "` when convenient (a --detach launch starts the witness beside the daemon)");
        }

        // --- admins ----------------------------------------------------------------------------
        [[nodiscard]] DoctorCheck check_admins(std::optional<Storage::Database>& db, const std::string& unavailable)
        {
            const std::string id = "admins";
            if (!db)
            {
                return skip(id, "not checked: " + unavailable);
            }
            const auto count = Storage::count_active_admins(*db);
            if (!count)
            {
                return fail(id, "cannot count the admin principals: " + count.error().message, "check the database (kaarne storage check)");
            }
            if (*count < 1)
            {
                return fail(id, "0 active admin principals", "kaarne --add-principal <slug> --admin (prints its token once)");
            }
            return ok(id, std::to_string(*count) + " active admin principal(s)");
        }

        // --- project wiring --------------------------------------------------------------------
        // --- org charts ------------------------------------------------------------------------
        // A workspace's default chart whose newest revision this binary refuses governs nothing, whatever
        // its enforcement says: a launch proceeds with one warning line. Red, so it is seen.
        [[nodiscard]] DoctorCheck check_org_charts(std::optional<Storage::Database>& db, const std::string& unavailable)
        {
            const std::string id = "org_charts";
            if (!db)
            {
                return skip(id, "not checked: " + unavailable);
            }
            const auto unreadable = Storage::list_unreadable_default_org_charts(*db);
            if (!unreadable)
            {
                return fail(id, "cannot read the org charts: " + unreadable.error().message, "check the database (kaarne storage check)");
            }
            if (unreadable->empty())
            {
                return ok(id, "every workspace default chart is readable");
            }
            std::string detail;
            std::string fix;
            for (const auto& item : *unreadable)
            {
                std::string reason = item.reason;
                for (std::size_t at = reason.find('\n'); at != std::string::npos; at = reason.find('\n', at))
                {
                    reason.replace(at, 1, ";");
                }
                detail += (detail.empty() ? "" : " | ") + std::string("workspace ") + item.workspace_slug + ": chart " + item.chart.name + " (" +
                    item.chart.enforcement + ") revision " + std::to_string(item.chart.latest_revision) +
                    " cannot be read: nothing is enforced (" + reason + ")";
                fix += (fix.empty() ? "" : "; ") + std::string("export it (GET /api/workspaces/") + item.workspace_slug + "/org-charts/" + item.chart.name +
                    "/export), change its first key to `" + std::string(Storage::kOrgChartFormatKey) +
                    "`, validate and import it as a new revision (Organisation page, or POST /api/workspaces/" + item.workspace_slug +
                    "/org-charts/validate then /import), and check it is still the workspace default";
            }
            return fail(id, detail, fix);
        }

        [[nodiscard]] DoctorCheck check_project_mcp_json(const DoctorOptions& options)
        {
            const std::string id = "project_mcp_json";
            const std::filesystem::path path = options.project_root / ".mcp.json";
            const auto content = file_exists(path) ? read_file(path) : std::nullopt;
            if (!content)
            {
                return fail(id, "no .mcp.json in " + utf8_string(options.project_root), "kaarne setup --role local (or --role client) in the project");
            }
            const auto parsed = nlohmann::json::parse(*content, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object())
            {
                return fail(id, utf8_string(path) + " is not a JSON object", "repair .mcp.json, then kaarne setup --role local");
            }
            // The active key registers the server.
            const nlohmann::json* server = nullptr;
            const std::string_view found_key = Brand::kMcpConfigKey;
            if (parsed.contains("mcpServers") && parsed.at("mcpServers").is_object())
            {
                const auto hit = parsed.at("mcpServers").find(std::string(found_key));
                if (hit != parsed.at("mcpServers").end() && hit->is_object())
                {
                    server = &*hit;
                }
            }
            if (server == nullptr)
            {
                return fail(id, utf8_string(path) + " has no mcpServers." + std::string(Brand::kMcpConfigKey) + " entry", "kaarne setup --role local (or --role client) in the project");
            }
            const bool http = server->contains("url");
            // A stdio entry whose two roots name different stores, while the project root holds its own
            // database, sends every session past that database (KAARNE_REPO_ROOT outranks KAARNE_PROJECT_ROOT). A
            // worktree-shaped file (no database under PROJECT_ROOT) is the intended split and stays ok. Only the two ROOT
            // values are read and printed.
            if (!http && server->contains("env") && server->at("env").is_object())
            {
                const auto& env = server->at("env");
                const auto root_of = [&env, &options](std::string_view suffix) -> std::pair<std::string, std::string> {
                    const std::string key = std::string(Brand::kEnvPrefix) + std::string(suffix);
                    const auto hit = env.find(key);
                    if (hit != env.end() && hit->is_string() && !hit->get<std::string>().empty())
                    {
                        std::filesystem::path value = path_from_utf8(hit->get<std::string>());
                        return {key, utf8_string(value.is_relative() ? options.project_root / value : value)};
                    }
                    return {};
                };
                const auto [project_key, project_value] = root_of("PROJECT_ROOT");
                const auto [repo_key, repo_value] = root_of("REPO_ROOT");
                if (!project_value.empty() && !repo_value.empty() && !same_directory(path_from_utf8(project_value), path_from_utf8(repo_value)))
                {
                    const std::string own_store = project_own_store_reason(path_from_utf8(project_value), /*count_checkout=*/false);
                    if (!own_store.empty())
                    {
                        return fail(id,
                            utf8_string(path) + ": " + project_key + " = " + project_value + " " + own_store + ", but " + repo_key + " = " + repo_value
                                + " makes every session open " + database_path_for_root(repo_value) + " instead",
                            "remove env." + repo_key + " from " + utf8_string(path)
                                + " (sessions then open the project's own database); a worktree created since copied this file -- check its .mcp.json too");
                    }
                }
            }
            return ok(id, utf8_string(path) + " registers the " + std::string(found_key) + " server (" + (http ? "http" : "stdio") + ")");
        }

        [[nodiscard]] DoctorCheck check_project_claude_md(const DoctorOptions& options, const SetupDetectedState& state)
        {
            return doctor_claude_md_check(state.claude_md_section, utf8_string(options.project_root), utf8_string(options.project_root / "CLAUDE.md"));
        }

        [[nodiscard]] DoctorCheck check_project_agents_md(const DoctorOptions& options, const SetupDetectedState& state)
        {
            return doctor_agents_md_check(state.agents_md_section, utf8_string(options.project_root), utf8_string(options.project_root / "AGENTS.md"));
        }

        // One kaarne hook entry of .claude/settings.json whose input names a workspace.
        struct HookWorkspaceRef
        {
            std::string entry; // "<event> hook <tool> (server <key>)", the name the finding quotes
            std::string slug;  // the input's "workspace" text
        };

        // The kaarne mcp_tool hooks of the settings text that carry a string input.workspace, in file order. An unreadable
        // file, another shape or a hook of another server yields nothing (the wiring checks above judge those).
        [[nodiscard]] std::vector<HookWorkspaceRef> hook_workspace_refs(const std::string& settings_text)
        {
            std::vector<HookWorkspaceRef> refs;
            const auto config = nlohmann::json::parse(settings_text, nullptr, false);
            if (config.is_discarded() || !config.is_object() || !config.contains("hooks") || !config.at("hooks").is_object())
            {
                return refs;
            }
            for (const auto& [event, groups] : config.at("hooks").items())
            {
                if (!groups.is_array())
                {
                    continue;
                }
                for (const auto& group : groups)
                {
                    if (!group.is_object() || !group.contains("hooks") || !group.at("hooks").is_array())
                    {
                        continue;
                    }
                    for (const auto& hook : group.at("hooks"))
                    {
                        if (!hook.is_object() || !hook.contains("input") || !hook.at("input").is_object())
                        {
                            continue;
                        }
                        const std::string server = hook.value("server", std::string());
                        if (server != Brand::kMcpConfigKey)
                        {
                            continue;
                        }
                        const auto& input = hook.at("input");
                        if (!input.contains("workspace") || !input.at("workspace").is_string())
                        {
                            continue;
                        }
                        refs.push_back({event + " hook " + hook.value("tool", std::string("?")) + " (server " + server + ")", input.at("workspace").get<std::string>()});
                    }
                }
            }
            return refs;
        }

        [[nodiscard]] DoctorCheck check_project_hooks(const DoctorOptions& options, const SetupDetectedState& state, std::optional<Storage::Database>& db,
            const std::string& unavailable)
        {
            const std::string id = "project_hooks";
            const std::string fix = "kaarne setup in the project (registers the hooks in .claude/settings.json)";
            if (!state.claude_settings_exists)
            {
                return fail(id, "no .claude/settings.json in " + utf8_string(options.project_root), fix);
            }
            if (!state.claude_settings_has_kaarne_hooks)
            {
                return fail(id, ".claude/settings.json registers no kaarne hooks", fix);
            }
            const std::string registered = ".claude/settings.json registers the kaarne hooks";
            // A hook input that names a workspace by an OLD slug still works (through rename_map) but
            // every call it makes is answered with a "now called" note; name the entry and the old slug.
            const auto settings_text = read_file(options.project_root / ".claude" / "settings.json");
            const auto refs = settings_text ? hook_workspace_refs(*settings_text) : std::vector<HookWorkspaceRef>{};
            if (refs.empty())
            {
                return ok(id, registered);
            }
            if (!db)
            {
                return ok(id, registered + "; hook workspaces not checked against renames: " + unavailable);
            }
            std::vector<std::string> stale;
            std::string current;
            for (const auto& ref : refs)
            {
                const auto resolved = Storage::resolve_workspace_slug(*db, ref.slug);
                if (!resolved)
                {
                    return fail(id, "cannot read the workspace renames: " + resolved.error().message, "check the database (kaarne storage check)");
                }
                if (*resolved && (*resolved)->renamed)
                {
                    stale.push_back(ref.entry + " names workspace \"" + ref.slug + "\", now called \"" + (*resolved)->slug + "\"");
                    current = (*resolved)->slug;
                }
            }
            if (!stale.empty())
            {
                return fail(id, ".claude/settings.json: " + join(stale, "; "),
                    "set that hook input's \"workspace\" to the current slug" + (stale.size() == 1 ? " \"" + current + "\"" : std::string()) +
                        " in .claude/settings.json (the old slug still answers, with a note on every call)");
            }
            return ok(id, registered + "; hook workspace slug(s) current");
        }

        // --- profiles + briefs -----------------------------------------------------------------
        struct ProfileFacts
        {
            bool read = false;
            std::vector<std::string> named_brief_refs; // sorted, unique
        };

        [[nodiscard]] DoctorCheck check_profiles(std::optional<Storage::Database>& db, const std::string& unavailable, ProfileFacts& facts)
        {
            const std::string id = "profiles";
            const std::string fix = "kaarne --import-profiles <workspace> <dir> (a roster exported with --export-profiles)";
            if (!db)
            {
                return skip(id, "not checked: " + unavailable);
            }
            const auto workspaces = Storage::list_workspaces(*db);
            if (!workspaces)
            {
                return fail(id, "cannot list the workspaces: " + workspaces.error().message, "check the database (kaarne storage check)");
            }
            if (workspaces->empty())
            {
                return fail(id, "no workspaces, so 0 profiles", "kaarne --add-workspace <slug>, then " + fix);
            }
            std::set<std::string> refs;
            std::vector<std::string> parts;
            std::vector<std::string> empty;
            for (const auto& workspace : *workspaces)
            {
                const auto profiles = Storage::list_agent_profiles(*db, workspace.workspace_id);
                if (!profiles)
                {
                    return fail(id, "cannot list the profiles of " + workspace.slug + ": " + profiles.error().message, "check the database (kaarne storage check)");
                }
                std::map<std::string, int> by_role;
                for (const auto& profile : *profiles)
                {
                    by_role[profile.role.empty() ? std::string("(no role)") : profile.role] += 1;
                    if (!profile.default_brief_ref.empty())
                    {
                        refs.insert(profile.default_brief_ref);
                    }
                }
                std::vector<std::string> roles;
                for (const auto& [role, count] : by_role)
                {
                    roles.push_back(role + " " + std::to_string(count));
                }
                parts.push_back(workspace.slug + ": " + std::to_string(profiles->size()) + (roles.empty() ? std::string() : " (" + join(roles, ", ") + ")"));
                if (profiles->empty())
                {
                    empty.push_back(workspace.slug);
                }
            }
            facts.read = true;
            facts.named_brief_refs.assign(refs.begin(), refs.end());
            const std::string detail = join(parts, "; ");
            if (!empty.empty())
            {
                return fail(id, detail + " -- 0 profiles in " + join(empty, ", "), "run --import-profiles: " + fix);
            }
            return ok(id, detail);
        }

        // The first line of a small metadata file, CR/LF trimmed; nullopt when unreadable.
        [[nodiscard]] std::optional<std::string> first_line(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            std::string line;
            std::getline(in, line);
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            {
                line.pop_back();
            }
            return line;
        }

        // LaunchBriefs' lookup root, without its git subprocess: resolve_brief_lookup_root's
        // step (2) runs `git rev-parse` through the process layer, and that spawn appends to
        // <home>/.kaarne/server.log -- a write the doctor must not make. Step (1) (the env anchor)
        // is LaunchBriefs' own; step (2) is the same answer read from the filesystem: the
        // nearest ancestor holding `.git`, and for a linked worktree (`.git` is a "gitdir:" file)
        // the primary checkout that owns its common git dir.
        [[nodiscard]] std::filesystem::path brief_lookup_root(const DoctorOptions& options)
        {
            if (options.brief_root_hint && dir_exists(path_from_utf8(*options.brief_root_hint)))
            {
                return Mcp::Tools::resolve_brief_lookup_root(options.brief_root_hint, {});
            }
            for (std::filesystem::path dir = options.project_root; !dir.empty(); dir = dir.parent_path())
            {
                const std::filesystem::path git = dir / ".git";
                if (dir_exists(git))
                {
                    return dir;
                }
                if (file_exists(git))
                {
                    const auto pointer = first_line(git);
                    if (pointer && pointer->starts_with("gitdir:"))
                    {
                        std::string text = pointer->substr(7);
                        text.erase(0, text.find_first_not_of(" \t"));
                        std::filesystem::path git_dir = path_from_utf8(text);
                        if (git_dir.is_relative())
                        {
                            git_dir = dir / git_dir;
                        }
                        std::filesystem::path common = git_dir;
                        if (const auto common_line = first_line(git_dir / "commondir"); common_line && !common_line->empty())
                        {
                            common = path_from_utf8(*common_line);
                            if (common.is_relative())
                            {
                                common = git_dir / common;
                            }
                        }
                        common = common.lexically_normal();
                        if (!common.empty() && !common.has_filename())
                        {
                            common = common.parent_path(); // a trailing separator
                        }
                        if (common.filename() == ".git" && dir_exists(common.parent_path()))
                        {
                            return common.parent_path();
                        }
                    }
                    return dir;
                }
                if (dir == dir.parent_path())
                {
                    break;
                }
            }
            return options.project_root;
        }

        [[nodiscard]] DoctorCheck check_briefs(const DoctorOptions& options, const ProfileFacts& facts)
        {
            const std::string id = "briefs";
            const std::filesystem::path root = brief_lookup_root(options);
            const std::filesystem::path dir = Mcp::Tools::briefs_directory(root);
            if (!dir_exists(dir))
            {
                return fail(id, "missing: " + utf8_string(dir), "commit the briefs (<name>@v<N>.md) to " + utf8_string(dir));
            }
            const auto known = Mcp::Tools::list_known_briefs(root);
            std::string detail = utf8_string(dir) + ": " + std::to_string(known.size()) + " brief(s)";
            if (!facts.read)
            {
                return ok(id, detail + " (the profiles' refs were not checked: no readable database)");
            }
            std::vector<std::string> missing;
            for (const auto& ref : facts.named_brief_refs)
            {
                if (std::find(known.begin(), known.end(), ref) == known.end())
                {
                    missing.push_back(ref);
                }
            }
            if (!missing.empty())
            {
                return fail(id, detail + "; named by a profile but missing: " + join(missing, ", "), "add the missing brief file(s) to " + utf8_string(dir));
            }
            return ok(id, detail + "; all " + std::to_string(facts.named_brief_refs.size()) + " ref(s) the profiles name are present");
        }

        // --- remote_access ----------------------------------------------------------
        // <home>/remote-access.json is read through RemoteAccess::Record's strict parser: an unknown key or any
        // invalid field is reported as the parse error, never as ok.
        [[nodiscard]] DoctorCheck check_remote_access(const DoctorOptions& options, std::optional<Storage::Database>& db, const std::string& unavailable)
        {
            const std::string id = "remote_access";
            const std::filesystem::path record_path = options.home_dir / "remote-access.json";
            if (!file_exists(record_path))
            {
                return skip(id, "no remote-access.json (remote access not set up)");
            }
            const auto read = RemoteAccess::read_record(record_path);
            if (!read || !*read)
            {
                return fail(id, read ? utf8_string(record_path) + " could not be read" : read.error(),
                    "delete it and run the remote access wizard again (Settings > Members & devices), or restore it from a backup");
            }
            const RemoteAccess::Record& record = **read;
            std::vector<RemoteAccess::StatusPeer> status_peers;
            status_peers.reserve(record.peers.size());
            for (const auto& peer : record.peers)
            {
                status_peers.push_back({peer.label, peer.address});
            }

            const RemoteAccess::DetectReport detected =
                options.remote_access_detect ? options.remote_access_detect() : RemoteAccess::detect(RemoteAccess::environment_options());
            const bool windows = detected.os == "windows";
            // Every text names the tunnel detection MATCHED; with none matched, the one the record names -- never the
            // default.
            const std::string matched = RemoteAccess::matched_tunnel_name(detected);
            const std::string tunnel = matched.empty() ? record.tunnel_name : matched;

            if (detected.state == RemoteAccess::State::NotInstalled)
            {
                return fail(id, "remote-access.json exists but WireGuard is not installed",
                    "install WireGuard (https://www.wireguard.com/install/) and start the " + tunnel +
                        " tunnel, or delete remote-access.json to turn remote access off");
            }
            if (detected.state == RemoteAccess::State::InstalledNoTunnel)
            {
                return fail(id, "remote-access.json exists but no " + tunnel + " tunnel is installed",
                    "install the tunnel again from the wizard (Settings > Members & devices > Remote access), or delete remote-access.json to turn remote access off");
            }
            if (detected.state == RemoteAccess::State::TunnelDown)
            {
                std::string why = "service stopped";
                for (const auto& entry : detected.tunnels)
                {
                    if (entry.is_kaarne && entry.service_state != "stopped" && entry.service_state != "down" && entry.service_state != "configured")
                    {
                        why = "adapter not present (service " + entry.service_state + ")";
                    }
                }
                return fail(id, "tunnel " + tunnel + " configured but " + why,
                    windows ? "start the " + tunnel + " tunnel in the WireGuard app, or `net start WireGuardTunnel$" + tunnel + "` as Administrator"
                            : "bring the tunnel up: `sudo wg-quick up " + tunnel + "` (or `sudo systemctl start wg-quick@" + tunnel + "`)");
            }

            // tunnel_up
            const RemoteAccess::FirewallReport firewall = options.remote_access_firewall
                ? options.remote_access_firewall()
                : RemoteAccess::read_firewall_rule(windows, RemoteAccess::run_process, getenv_string("SystemRoot").value_or(std::string()));

            std::string detail = "WireGuard" + (detected.wireguard.version.empty() ? std::string() : " " + detected.wireguard.version) + "; tunnel " +
                                 tunnel + " up (" + (detected.adapter.address.empty() ? std::string("no address") : detected.adapter.address);
            if (record.port > 0)
            {
                detail += ", UDP " + std::to_string(record.port);
            }
            detail += "); " + std::to_string(record.peers.size()) + (record.peers.size() == 1 ? " peer" : " peers");

            switch (firewall.state)
            {
            case RemoteAccess::FirewallState::Present:
                detail += "; firewall rule present" + std::string(firewall.enabled && !*firewall.enabled ? " (disabled)" : "");
                break;
            case RemoteAccess::FirewallState::Absent:
                detail += "; firewall rule \"" + std::string(RemoteAccess::kFirewallRuleName) + "\" absent";
                break;
            case RemoteAccess::FirewallState::Unavailable:
                detail += "; firewall rule not read (" + firewall.reason + ")";
                break;
            case RemoteAccess::FirewallState::NotApplicable:
                detail += "; firewall rule not checked (" + firewall.reason + ")";
                break;
            }

            if (!db)
            {
                detail += "; phones seen over the tunnel not checked (" + unavailable + ")";
            }
            else
            {
                const auto devices = Storage::list_device_tokens(*db);
                if (!devices)
                {
                    detail += "; phones seen over the tunnel not checked (" + devices.error().message + ")";
                }
                else
                {
                    std::vector<RemoteAccess::DeviceSeenRow> rows;
                    rows.reserve(devices->size());
                    for (const auto& device : *devices)
                    {
                        rows.push_back({device.label, device.last_remote_addr, device.last_used_at});
                    }
                    const auto peers = RemoteAccess::peer_status(status_peers, rows);
                    detail += "; " + std::to_string(RemoteAccess::peers_seen(peers)) + " of " + std::to_string(peers.size()) +
                              (peers.size() == 1 ? " phone" : " phones") + " seen over the tunnel";
                }
            }
            detail += "; handshakes not read (needs Administrator)";
            return ok(id, detail);
        }

        // --- endpoints -------------------------------------------------------------------------
        struct EndpointUrl
        {
            std::string scheme;
            std::string origin; // scheme://host[:port]
            std::string path;   // "" or "/..." without a trailing slash
        };

        [[nodiscard]] std::optional<EndpointUrl> split_base_url(const std::string& base_url)
        {
            const auto scheme_end = base_url.find("://");
            if (scheme_end == std::string::npos || scheme_end == 0)
            {
                return std::nullopt;
            }
            EndpointUrl url;
            url.scheme = base_url.substr(0, scheme_end);
            std::transform(url.scheme.begin(), url.scheme.end(), url.scheme.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const auto path_start = base_url.find('/', scheme_end + 3);
            url.origin = base_url.substr(0, path_start);
            url.path = path_start == std::string::npos ? std::string() : base_url.substr(path_start);
            while (!url.path.empty() && url.path.back() == '/')
            {
                url.path.pop_back();
            }
            return url;
        }

        // The cheapest unauthenticated route each server kind answers; any HTTP status below
        // 500 (a 401/404 included) means the server is up.
        [[nodiscard]] std::string health_path(const Storage::EndpointRow& row, const EndpointUrl& url)
        {
            if (row.server_kind == "ollama")
            {
                return "/api/version";
            }
            if (row.server_kind == "llama_server")
            {
                return "/health";
            }
            return url.path.empty() ? std::string("/v1/models") : url.path + "/models";
        }

        [[nodiscard]] DoctorCheck check_endpoints(const DoctorOptions& options, std::optional<Storage::Database>& db, const std::string& unavailable)
        {
            const std::string id = "endpoints";
            if (!db)
            {
                return skip(id, "not checked: " + unavailable);
            }
            const auto endpoints = Storage::list_endpoints(*db);
            if (!endpoints)
            {
                return fail(id, "cannot list the endpoints: " + endpoints.error().message, "check the database (kaarne storage check)");
            }
            if (endpoints->empty())
            {
                return skip(id, "no endpoints configured");
            }
            std::vector<std::string> parts;
            std::vector<std::string> down;
            for (const auto& row : *endpoints)
            {
                // The label names the endpoint; its base URL is never printed (it may carry userinfo).
                const std::string name = row.label.empty() ? row.endpoint_id : row.label;
                const auto credentials = Storage::list_credentials_for_endpoint(*db, row.endpoint_id);
                const std::string credential = credentials ? (credentials->empty() ? "credential: no" : "credential: yes") : "credential: unknown";
                std::string state;
                const auto url = split_base_url(row.base_url);
                if (row.base_url.empty())
                {
                    state = "no base URL, not probed";
                }
                else if (!url)
                {
                    state = "base URL is not a URL";
                    down.push_back(name);
                }
                else if (const bool loopback = is_loopback_address(extract_host_from_base_url(row.base_url)) ||
                             is_loopback_peer(extract_host_from_base_url(row.base_url));
                         !loopback && !row.allow_remote)
                {
                    state = "remote and allow_remote is off, not probed";
                }
                else if (url->scheme != "http")
                {
                    state = url->scheme + " endpoint, not probed by this build";
                }
                else
                {
                    httplib::Client client(url->origin);
                    if (!client.is_valid())
                    {
                        state = "base URL is not usable";
                        down.push_back(name);
                    }
                    else
                    {
                        client.set_connection_timeout(options.http_timeout_seconds);
                        client.set_read_timeout(options.http_timeout_seconds);
                        client.set_keep_alive(false);
                        const std::string path = health_path(row, *url);
                        const auto res = client.Get(path);
                        if (!res)
                        {
                            state = "unreachable (" + httplib::to_string(res.error()) + ")";
                            down.push_back(name);
                        }
                        else if (res->status >= 500)
                        {
                            state = "unhealthy (HTTP " + std::to_string(res->status) + " on " + path + ")";
                            down.push_back(name);
                        }
                        else
                        {
                            state = "reachable (HTTP " + std::to_string(res->status) + " on " + path + ")";
                        }
                    }
                }
                parts.push_back(name + ": " + state + ", " + credential);
            }
            const std::string detail = join(parts, "; ");
            if (!down.empty())
            {
                return fail(id, detail, "start the server behind " + join(down, ", ") + ", or fix its base URL in Settings > Endpoints");
            }
            return ok(id, detail);
        }

        // An empty variable is treated as unset (Windows cannot even hold one).
        [[nodiscard]] std::optional<std::string> nonempty_env(const char* name)
        {
            auto value = getenv_string(name);
            if (value && value->empty())
            {
                return std::nullopt;
            }
            return value;
        }

        [[nodiscard]] std::optional<int> parse_port(const std::string& text)
        {
            int port = 0;
            const auto result = std::from_chars(text.data(), text.data() + text.size(), port);
            if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || port < 1 || port > 65535)
            {
                return std::nullopt;
            }
            return port;
        }
    } // namespace

    // Never prescribe a setup that refuses or removes user
    // text. A file setup would refuse, and every further section setup keeps (also one it cannot replace in place),
    // are named by file and line for a hand fix; the setup fix is given only where setup replaces the one managed
    // section or prepends.
    DoctorCheck doctor_claude_md_check(const ClaudeMdDetection& found, const std::string& project_root, const std::string& path)
    {
        const std::string id = "project_claude_md";
        const int expected = claudemd_section_version();
        const std::string fix = "kaarne setup in the project (writes the <kaarne> span in place; bytes outside it are kept)";
        if (!found.file_exists)
        {
            return fail(id, "no CLAUDE.md in " + project_root, fix);
        }
        if (found.refusal)
        {
            return fail(id, *found.refusal + "; setup refuses this file",
                "fix or remove the stray marker at " + path + ":" + std::to_string(found.refusal_line) +
                    " by hand (setup never guesses at a section), then kaarne setup in the project");
        }
        if (found.extra_sections > 0)
        {
            const std::string lines = std::to_string(found.extra_first_line) + "-" + std::to_string(found.extra_last_line);
            const std::string more = found.extra_sections > 1 ? " (" + std::to_string(found.extra_sections) + " more in all)" : std::string();
            if (found.block_present)
            {
                return fail(id, "CLAUDE.md lines " + lines + " hold a second Kaarne section (<kaarne>) besides the one at lines " +
                        std::to_string(found.section_first_line) + "-" + std::to_string(found.section_last_line) + more +
                        "; setup keeps it (it may be your own text)",
                    "remove " + path + " lines " + lines + " by hand if it is a stale copy (kaarne setup never deletes it)");
            }
            return fail(id, "CLAUDE.md lines " + lines + " hold a Kaarne section (<kaarne>)" + more +
                    " setup does not replace in place (it has no kaarne-section-version line; it may be your own text): setup would keep"
                    " it and add a new <kaarne> section above",
                "remove or fix " + path + " lines " + lines + " by hand (kaarne setup never deletes it), then kaarne setup in the project");
        }
        if (!found.block_present)
        {
            return fail(id, "CLAUDE.md has no <kaarne> span", "kaarne setup in the project (prepends the <kaarne> span and a blank line; every existing byte is kept)");
        }
        if (!found.existing_version)
        {
            return fail(id, "CLAUDE.md's <kaarne> span has no version marker; this binary writes v" + std::to_string(expected), fix);
        }
        if (*found.existing_version != expected)
        {
            return fail(id, "CLAUDE.md's <kaarne> span is v" + std::to_string(*found.existing_version) + "; this binary writes v" + std::to_string(expected), fix);
        }
        return ok(id, "CLAUDE.md <kaarne> span v" + std::to_string(expected));
    }

    // A project AGENTS.md that holds two or more Kaarne sections is red; one GENERATED section (a
    // <kaarne> one with a kaarne-agents-section-version line) is named. Prose, inline code and quoted, indented or
    // fenced examples are not sections. setup never modifies AGENTS.md, so every fix is a hand edit.
    DoctorCheck doctor_agents_md_check(const ClaudeMdDetection& found, const std::string& project_root, const std::string& path)
    {
        const std::string id = "project_agents_md";
        if (!found.file_exists)
        {
            return ok(id, "no AGENTS.md in " + project_root + " (optional; nothing to check)");
        }
        const auto lines_of = [](const ClaudeMdDetection::SectionLines& s) { return std::to_string(s.first_line) + "-" + std::to_string(s.last_line); };
        if (found.sections.size() >= 2)
        {
            const std::string lines = lines_of(found.sections[1]);
            return fail(id, "AGENTS.md lines " + lines + " hold a second Kaarne section besides the one at lines " + lines_of(found.sections[0]) +
                    (found.sections.size() > 2 ? " (" + std::to_string(found.sections.size()) + " in all)" : std::string()) +
                    "; worktree provisioning refuses to rewrite it",
                "remove " + path + " lines " + lines + " by hand if it is a stale copy (setup never modifies AGENTS.md)");
        }
        if (found.sections.empty())
        {
            return ok(id, "AGENTS.md has no generated Kaarne section");
        }
        const auto& s = found.sections[0];
        if (s.versioned)
        {
            return ok(id, "AGENTS.md generated section uses <kaarne> (lines " + lines_of(s) + ")");
        }
        return ok(id, "AGENTS.md has no generated Kaarne section");
    }


    const std::vector<std::string>& doctor_check_ids()
    {
        static const std::vector<std::string> kIds = {
            "binaries", "web_root", "home", "config", "database", "daemon", "daemon_job", "daemon_parent", "daemon_witness", "agent_hosts", "admins", "org_charts",
            "project_mcp_json", "project_claude_md", "project_agents_md", "project_hooks", "profiles", "briefs", "remote_access", "endpoints",
        };
        return kIds;
    }

    DoctorReport run_doctor_checks(const DoctorOptions& options)
    {
        DoctorReport report;
        report.version = std::string(kVersion);
        // A check that throws (a filesystem or JSON surprise) becomes its own red line, never an
        // escaped exception.
        const auto guarded = [&report](const std::string& id, const auto& run) {
            try
            {
                report.checks.push_back(run());
            }
            catch (const std::exception& error)
            {
                report.checks.push_back(fail(id, std::string("the check itself failed: ") + error.what(), "report this as a kaarne bug"));
            }
        };

        std::optional<Storage::Database> db;
        std::string unavailable = "the database was not checked";
        ProfileFacts facts;
        std::optional<SetupDetectedState> state;
        const auto project_state = [&]() -> const SetupDetectedState& {
            if (!state)
            {
                state = detect_setup_state(utf8_string(options.project_root));
            }
            return *state;
        };

        guarded("binaries", [&] { return check_binaries(options); });
        guarded("web_root", [&] { return check_web_root(options); });
        guarded("home", [&] { return check_home(options); });
        guarded("config", [&] { return check_config(options); });
        guarded("database", [&] { return check_database(options, db, unavailable); });
        guarded("daemon", [&] { return check_daemon(options); });
        std::optional<DaemonJobReading> live_daemon_job;
        const LiveDaemonJob live_job = [&]() -> const DaemonJobReading& {
            if (!live_daemon_job)
            {
                live_daemon_job = probe_live_daemon_job(options);
            }
            return *live_daemon_job;
        };
        guarded("daemon_job", [&] { return check_daemon_job(options, live_job); });
        guarded("daemon_parent", [&] { return check_daemon_parent(options, live_job); });
        guarded("daemon_witness", [&] { return check_daemon_witness(options); });
        guarded("agent_hosts", [&] { return check_agent_hosts(options, db, unavailable); });
        guarded("admins", [&] { return check_admins(db, unavailable); });
        guarded("org_charts", [&] { return check_org_charts(db, unavailable); });
        guarded("project_mcp_json", [&] { return check_project_mcp_json(options); });
        guarded("project_claude_md", [&] { return check_project_claude_md(options, project_state()); });
        guarded("project_agents_md", [&] { return check_project_agents_md(options, project_state()); });
        guarded("project_hooks", [&] { return check_project_hooks(options, project_state(), db, unavailable); });
        guarded("profiles", [&] { return check_profiles(db, unavailable, facts); });
        guarded("briefs", [&] { return check_briefs(options, facts); });
        guarded("remote_access", [&] { return check_remote_access(options, db, unavailable); });
        guarded("endpoints", [&] { return check_endpoints(options, db, unavailable); });

        for (const auto& check : report.checks)
        {
            if (check.status == "fail")
            {
                report.ok = false;
            }
        }
        return report;
    }

    namespace
    {
        struct DoctorCounts
        {
            int ok = 0;
            int warn = 0;
            int fail = 0;
            int skip = 0;
        };

        [[nodiscard]] DoctorCounts tally(const DoctorReport& report)
        {
            DoctorCounts counts;
            for (const auto& check : report.checks)
            {
                (check.status == "ok" ? counts.ok : (check.status == "warn" ? counts.warn : (check.status == "fail" ? counts.fail : counts.skip))) += 1;
            }
            return counts;
        }
    } // namespace

    std::string doctor_report_json(const DoctorReport& report)
    {
        nlohmann::ordered_json out = nlohmann::ordered_json::object();
        out["schema"] = kDoctorJsonSchema;
        out["version"] = report.version;
        out["ok"] = report.ok;
        out["checks"] = nlohmann::ordered_json::array();
        for (const auto& check : report.checks)
        {
            nlohmann::ordered_json item = nlohmann::ordered_json::object();
            item["id"] = check.id;
            item["status"] = check.status;
            item["detail"] = check.detail;
            if (check.fix)
            {
                item["fix"] = *check.fix;
            }
            out["checks"].push_back(std::move(item));
        }
        const DoctorCounts counts = tally(report);
        out["counts"] = {{"ok", counts.ok}, {"warn", counts.warn}, {"fail", counts.fail}, {"skip", counts.skip}};
        return out.dump(2);
    }

    std::string doctor_report_text(const DoctorReport& report)
    {
        std::size_t width = 0;
        for (const auto& check : report.checks)
        {
            width = std::max(width, check.id.size());
        }
        const DoctorCounts counts = tally(report);
        std::ostringstream out;
        out << "kaarne doctor -- kaarne " << report.version << "\n";
        for (const auto& check : report.checks)
        {
            const std::string tag = check.status == "ok" ? "[ ok ]" : (check.status == "warn" ? "[warn]" : (check.status == "fail" ? "[FAIL]" : "[skip]"));
            out << "  " << tag << " " << check.id << std::string(width - check.id.size(), ' ') << "  " << check.detail << "\n";
            if (check.fix)
            {
                out << "         " << std::string(width, ' ') << "  fix: " << *check.fix << "\n";
            }
        }
        out << (report.ok ? "all checks passed" : "some checks failed") << ": " << counts.ok << " ok, " << counts.warn << " warn, " << counts.fail << " failed, " << counts.skip << " skipped\n";
        return out.str();
    }

    DoctorOptions doctor_options_from_environment(std::optional<int> port, const std::optional<std::filesystem::path>& project_root)
    {
        DoctorOptions options;
        options.exe_path = Platform::self_exe();
        options.home_dir = Orchestrator::kaarne_home_dir();
        const auto home_env = nonempty_env("KAARNE_HOME");
        options.home_source = home_env ? "env" : "default";

        std::error_code ec;
        options.project_root = project_root ? *project_root : std::filesystem::current_path(ec);
        options.project_root = std::filesystem::absolute(options.project_root, ec).lexically_normal();

        const auto repo_root = nonempty_env("KAARNE_REPO_ROOT");
        const auto project_root_env = nonempty_env("KAARNE_PROJECT_ROOT");
        const auto claude_project_dir = nonempty_env("CLAUDE_PROJECT_DIR");
        // A private KAARNE_HOME owns its database, same as Server::create.
        const auto private_home = explicit_private_kaarne_home();
        std::filesystem::path database;
        if (project_root && !repo_root && !private_home)
        {
            // An explicit --project-root names the project whose database is checked; it beats the ambient
            // KAARNE_PROJECT_ROOT / CLAUDE_PROJECT_DIR and the home default. An explicit KAARNE_REPO_ROOT and a private
            // KAARNE_HOME keep winning (ProjectRoot.cpp, resolve_database_path_with_source), so they are asked first.
            database = path_from_utf8(database_path_for_root(utf8_string(options.project_root)));
            options.database_source = "--project-root";
        }
        else
        {
            const auto resolved = resolve_database_path_with_source(private_home, repo_root, project_root_env, claude_project_dir, kDefaultDatabasePath);
            database = path_from_utf8(resolved.path);
            options.database_source = resolved.source == "repo-root"            ? "KAARNE_REPO_ROOT"
                : resolved.source == "project-root"                           ? "KAARNE_PROJECT_ROOT"
                : resolved.source == "claude-project-dir"                     ? "CLAUDE_PROJECT_DIR"
                : resolved.source == "dev-checkout"                           ? "the source checkout in the working directory"
                : resolved.source == "KAARNE_HOME"                            ? "KAARNE_HOME"
                                                                              : "the default ~/.kaarne";
        }
        if (database.is_relative())
        {
            database = options.project_root / database;
        }
        options.database_path = utf8_string(database.lexically_normal());

        const auto storage = Orchestrator::resolve_storage_config();
        if (!storage)
        {
            options.storage_refusal = storage.error().message;
        }
        else if (storage->backend != Orchestrator::StorageBackend::Sqlite)
        {
            // A server backend with a driver in this build gets its own database check; one without
            // stays refused by name.
            if (Orchestrator::storage_backend_available(storage->backend))
            {
                options.server_storage = Orchestrator::storage_config_for(*storage, options.database_path);
            }
            else
            {
                options.storage_refusal = Orchestrator::storage_backend_unavailable_message(storage->backend);
            }
        }

        options.web_root_env = nonempty_env("KAARNE_WEB_ROOT");
        options.brief_root_hint = own_repo_root_env(repo_root, project_root_env, claude_project_dir);

        options.daemon_host = local_client_host_for_bind(nonempty_env("KAARNE_HTTP_BIND").value_or("127.0.0.1"));
        if (port)
        {
            options.daemon_port = *port;
            options.port_source = "--port";
        }
        else if (const auto env_port = DaemonControl::port_from_env())
        {
            options.daemon_port = *env_port;
            options.port_source = "KAARNE_HTTP_PORT";
        }
        else if (const auto record = DaemonControl::read_daemon_record(DaemonControl::daemon_record_path()); record && record->port > 0)
        {
            options.daemon_port = record->port;
            options.port_source = "the daemon record";
            if (!record->bind.empty())
            {
                options.daemon_host = local_client_host_for_bind(record->bind);
            }
        }
        else
        {
            options.daemon_port = kDefaultDaemonPort;
            options.port_source = "the default";
        }
        return options;
    }

    int run_doctor(const std::vector<std::string>& args)
    {
        return run_doctor(args, std::cout, std::cerr, doctor_options_from_environment);
    }

    int run_doctor(const std::vector<std::string>& args, std::ostream& out, std::ostream& err, const DoctorOptionsResolver& resolve)
    {
        bool json = false;
        std::optional<int> port;
        std::optional<std::filesystem::path> project_root;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const std::string& arg = args[i];
            if (arg == "--help" || arg == "-h" || arg == "help")
            {
                out << kDoctorUsage;
                return 0;
            }
            if (arg == "--json")
            {
                json = true;
                continue;
            }
            if (arg == "--port" || arg == "--project-root")
            {
                if (i + 1 >= args.size())
                {
                    err << "kaarne doctor: " << arg << " needs a value\n" << kDoctorUsage;
                    return 2;
                }
                const std::string& value = args[++i];
                if (arg == "--port")
                {
                    port = parse_port(value);
                    if (!port)
                    {
                        err << "kaarne doctor: --port must be a number from 1 to 65535\n" << kDoctorUsage;
                        return 2;
                    }
                }
                else
                {
                    if (value.empty())
                    {
                        err << "kaarne doctor: --project-root needs a directory\n" << kDoctorUsage;
                        return 2;
                    }
                    project_root = path_from_utf8(value);
                }
                continue;
            }
            err << "kaarne doctor: unknown argument \"" << arg << "\"\n" << kDoctorUsage;
            return 2;
        }

        try
        {
            const DoctorReport report = run_doctor_checks(resolve(port, project_root));
            out << (json ? doctor_report_json(report) + "\n" : doctor_report_text(report));
            out.flush();
            return report.ok ? 0 : 1;
        }
        catch (const std::exception& error)
        {
            err << "kaarne doctor: " << error.what() << std::endl;
            return 1;
        }
    }
} // namespace kaarne
