// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// `kaarne doctor [--json] [--port N] [--project-root DIR]` -- ONE read-only
// report of the installed instance, one green/red line per check, and
// INSTALL.md's last step.
//
// READ-ONLY, strictly: nothing is created, written, migrated or chmod'ed.
// The database is opened SQLITE_OPEN_READONLY (Storage::Database::
// open_read_only) and only when the file already exists -- a missing
// database is a red "missing", never created. The daemon and the endpoints
// get one unauthenticated GET each; no token is ever sent.
//
// NEVER PRINTED: a token, a credential (or its ref), a config.json value
// (only its key NAMES), an endpoint base URL (it may carry userinfo).
//
// Exit codes: 0 every check ok (or warn, or skip), 1 any check failed, 2 usage.
//
// Checks, in this fixed order with these stable ids:
//   binaries          kaarne, kaarne-index, kaarne-agent-host and (Windows) kaarne-interrupt-helper in one directory
//   web_root          the dashboard directory, as Mcp::resolve_web_root finds it
//   home              KAARNE_HOME (or ~/.kaarne) resolved and present
//   config            <home>/config.json readable -- key names listed
//   database          SQLite: the file the daemon would open: present, opens read-only, schema = this binary's.
//                     A server backend (Postgres): the configured server opened as a READER (never a schema
//                     create) -- reachability (bounded by the driver's connect timeout), server version, schema version =
//                     this binary's, and the WAL posture (wal_level, synchronous_commit), all from Connection::storage_facts();
//                     the DSN is shown only through storage_target_for_log (never user-info or password)
//   daemon            GET /api/version on the configured port: running + same version, or "not running"
//   daemon_job        the daemon's job-object membership, parent and breakaway: RED when it sits in a job whose
//                     closing kills it (KILL_ON_JOB_CLOSE) or whose limits cannot be read; WARN when the job refuses breakaway
//                     but does not kill on close; skip when no daemon runs
//   daemon_parent     who holds the daemon's parent pid number now (Mcp/DaemonJobTrace.hpp).
//                     RED when a process younger than the daemon holds it (named: image, pid, creation time -- a tree kill
//                     that follows parent pid numbers from that process ends the daemon), and when the daemon does not hold
//                     the number and it is free; ok when it names a process no younger than the daemon (parentPinned=yes,
//                     or the parent is still alive); skip when no daemon runs
//   daemon_witness    is a death witness alive for the daemon <home>/daemon-process.json
//                     names (the witness record names the same pid + creation time AND the witness is alive by its own pid + start
//                     token)? ok when one is; RED for a --detach'ed daemon without one (its end would go unrecorded); skip when no
//                     daemon is running or it runs in the foreground (only --detach starts a witness)
//   agent_hosts       the per-session agent hosts: those alive by (pid, start token) from
//                     the agent_session rows; RED for an orphan host (alive, no running row) or an orphan spool file under
//                     <home>/agent-spool; stale kaarne-agent-host.exe.old-* images no running host uses are listed (still ok)
//   admins            at least one active admin principal (a count only)
//   project_mcp_json  <project>/.mcp.json has the kaarne server
//   project_claude_md <project>/CLAUDE.md <kaarne> span version = this binary's. RED on a missing span or another version
//                     (fix: setup); on a further section setup keeps (or one it cannot replace in place) or a stray marker
//                     setup refuses (fix: by hand, file and line named -- setup never deletes user text)
//   project_agents_md <project>/AGENTS.md: RED on two or more Kaarne sections, hand-fix line (setup never modifies AGENTS.md);
//                     ok with one generated (versioned) <kaarne> section, without one or without the file
//   project_hooks     <project>/.claude/settings.json registers the kaarne hooks; RED when a kaarne hook's input.workspace is an OLD
//                     slug in rename_map (the entry and the old slug are named; the live slug is read-only, never rewritten)
//   profiles          roster profiles per workspace, counted by role (0 = red)
//   briefs            <brief root>/.kaarne/briefs present with every ref the profiles name
//   remote_access     skip with no <home>/remote-access.json; ok when the WireGuard tunnel the record names (else kaarne) is up (peers, the
//                     firewall rule "Kaarne mobile over WireGuard", phones seen over the tunnel from the device rows; handshakes
//                     are not read -- `wg show` needs Administrator and Kaarne never elevates); RED when the record exists but the
//                     tunnel is down, absent or WireGuard is gone. Prints no key.
//   endpoints         each endpoint's health GET (loopback unless allow_remote), credential yes/no

#include "kaarne/ClaudeMdSection.hpp" // ClaudeMdDetection
#include "kaarne/DaemonControl.hpp" // WitnessStatus
#include "kaarne/Mcp/DaemonJobTrace.hpp"
#include "kaarne/RemoteAccess/Detect.hpp"
#include "kaarne/RemoteAccess/Status.hpp"
#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/DriverRegistry.hpp"

#include <expected>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

namespace kaarne
{
    // One live process whose image is a kaarne-agent-host (the live table, or a test's plant).
    struct DoctorHostProcess
    {
        long long pid = 0;
        unsigned long long start_token = 0; // Platform::start_token(pid)
        std::string image_path;             // the full executable path (UTF-8)
    };

    // What the daemon_job check reads about the live daemon: not running, or its pid and its job facts.
    struct DaemonJobReading
    {
        bool running = false;
        long long pid = 0;
        DaemonJobFacts facts;
        bool facts_from_daemon = false; // false: measured from outside (an older daemon without `job` on /api/version)
    };

    // What the daemon_parent check reads: the live daemon's own word about its parent
    // (facts.parent_pid, facts.parent_pinned, facts.parent_pin_reason) and an outside look at that pid number.
    struct DaemonParentReading
    {
        bool running = false;
        long long pid = 0;
        DaemonJobFacts facts;
        unsigned long long daemon_created = 0; // the daemon's start token; 0 = unreadable
        PidHolder holder;                      // what has the daemon's parent pid number right now
    };

    // Everything the checks read from the environment, resolved once up
    // front -- so a test drives every check from scratch roots it owns and
    // the doctor can never fall through to a real instance.
    struct DoctorOptions
    {
        std::filesystem::path exe_path;      // this binary (Platform::self_exe()); its directory holds the siblings
        std::filesystem::path home_dir;      // Orchestrator::kaarne_home_dir()
        std::string home_source = "default"; // "env" (KAARNE_HOME) | "default"
        std::filesystem::path project_root;  // --project-root, else the working directory
        std::string database_path;           // resolve_database_path(...), made absolute against project_root
        // Where database_path came from, as the database line prints it after "(from ": "--project-root", "KAARNE_REPO_ROOT",
        // "KAARNE_HOME", "KAARNE_PROJECT_ROOT", "CLAUDE_PROJECT_DIR", "the source checkout in the working directory" or
        // "the default ~/.kaarne". Empty = the line names no source (a caller that sets only database_path).
        std::string database_source;
        std::optional<std::string> storage_refusal; // set when the configured storage backend is not usable by this build
        // A server backend this build can serve: the configured storage the database check opens as a
        // reader instead of the SQLite file. Unset = the SQLite file path above (or storage_refusal).
        std::optional<Storage::StorageConfig> server_storage;
        // How the database check opens `server_storage`. Empty = Storage::open_storage(config, Reader); tests inject.
        std::function<std::expected<Storage::Database, Error>(const Storage::StorageConfig&)> open_server_storage;
        std::optional<std::string> web_root_env;    // KAARNE_WEB_ROOT as read
        std::optional<std::string> brief_root_hint; // own_repo_root_env(...) -- LaunchBriefs' first lookup root
        std::string daemon_host = "127.0.0.1";
        int daemon_port = 8779;
        std::string port_source = "default"; // "flag" | "env" | "record" | "default"
        int http_timeout_seconds = 3;
        // The agent_hosts check's view of the machine: every live process whose image is named kaarne-agent-host*.
        // Empty = read the real process table; tests inject a fixed list so a case never scans the machine.
        std::function<std::vector<DoctorHostProcess>()> host_processes;
        // The daemon_job check's reading of the live daemon. Empty = GET /api/version on daemon_host:daemon_port; tests
        // inject a fake so a case never inspects a real process.
        std::function<DaemonJobReading()> daemon_job_probe;
        // The daemon_parent check's reading. Empty = GET /api/version on daemon_host:daemon_port, then the
        // daemon's creation time and the holder of its parent pid number from the live process table; tests inject a
        // fake so a case never inspects a real process.
        std::function<DaemonParentReading()> daemon_parent_probe;
        // The daemon_witness check's reading. Empty = DaemonControl::daemon_witness_status(home_dir); tests
        // inject a fake so a case never inspects a real process.
        std::function<DaemonControl::WitnessStatus()> daemon_witness_probe;
        // The remote_access check's two reads, only taken when <home>/remote-access.json exists. Empty = the real ones
        // (RemoteAccess::detect over environment_options(); the unprivileged `netsh ... show rule`); tests inject fakes
        // so a case never inspects this machine's WireGuard or firewall.
        std::function<RemoteAccess::DetectReport()> remote_access_detect;
        std::function<RemoteAccess::FirewallReport()> remote_access_firewall;
    };

    struct DoctorCheck
    {
        std::string id;
        std::string status; // "ok" | "warn" | "fail" | "skip" (warn: passes, the text is a warning; never fails the report)
        std::string detail;
        std::optional<std::string> fix; // present on a fail
    };

    struct DoctorReport
    {
        std::string version; // kaarne::kVersion
        bool ok = true;      // no check failed
        std::vector<DoctorCheck> checks;
    };

    // The project_claude_md / project_agents_md verdicts from the file's reading alone (pure; the
    // section differential test calls them on every generated file). `project_root` is named in a message, `path`
    // is the file a hand fix names.
    [[nodiscard]] DoctorCheck doctor_claude_md_check(const ClaudeMdDetection& found, const std::string& project_root, const std::string& path);
    [[nodiscard]] DoctorCheck doctor_agents_md_check(const ClaudeMdDetection& found, const std::string& project_root, const std::string& path);

    // The stable check ids, in report order.
    [[nodiscard]] const std::vector<std::string>& doctor_check_ids();

    [[nodiscard]] DoctorReport run_doctor_checks(const DoctorOptions& options);

    // {"schema":1,"version":...,"ok":...,"checks":[{"id","status","detail"[,"fix"]}...],"counts":{"ok","warn","fail","skip"}}, key order fixed.
    [[nodiscard]] std::string doctor_report_json(const DoctorReport& report);
    [[nodiscard]] std::string doctor_report_text(const DoctorReport& report);

    // The live inputs: env (KAARNE_HOME, KAARNE_REPO_ROOT, KAARNE_PROJECT_ROOT,
    // CLAUDE_PROJECT_DIR, KAARNE_WEB_ROOT, KAARNE_HTTP_PORT, KAARNE_HTTP_BIND),
    // the working directory, the daemon record, Platform::self_exe(). `port`
    // / `project_root` are the --port / --project-root overrides.
    [[nodiscard]] DoctorOptions doctor_options_from_environment(std::optional<int> port, const std::optional<std::filesystem::path>& project_root);

    // `kaarne doctor`'s entry point (args after the word "doctor"). Prints the
    // report on stdout, usage errors on stderr; returns the exit code.
    [[nodiscard]] int run_doctor(const std::vector<std::string>& args);

    // The same, with the streams and the option resolver injected (tests pass
    // scratch roots; run_doctor above passes doctor_options_from_environment).
    using DoctorOptionsResolver = std::function<DoctorOptions(std::optional<int> port, const std::optional<std::filesystem::path>& project_root)>;
    [[nodiscard]] int run_doctor(const std::vector<std::string>& args, std::ostream& out, std::ostream& err, const DoctorOptionsResolver& resolve);
} // namespace kaarne
