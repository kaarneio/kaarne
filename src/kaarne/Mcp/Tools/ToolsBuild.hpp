// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Platform/Process.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/BuildJobStore.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The `build` MCP tool: configure/build/test/all spawn a job that
// runs the calling session's own worktree's generated kaarne-build.bat/.sh
// (Worktree.cpp's own launcher — this tool never re-derives the build
// recipe); `status` polls a job by id, with an optional bounded long-poll
// (`wait` seconds) for its terminal status in the same call. See
// ToolsBuild.cpp's own top-of-file comment for the full design (working-
// dir resolution, the primary-checkout refusal, the background-job
// shape). It also has action="cancel" — see
// cancel_build_job's own comment below for the two-tier cancel discipline
// (live handle first, pid+image guard fallback second).
namespace kaarne::Mcp::Tools
{
    // configure/build/test/all/status/wait/cancel. Registered via
    // KAARNE_TOOL_GROUPS.
    void register_build_tools(std::vector<Server::Tool>& tools);

    // The two halves of GET
    // /api/build-machine, served from the code `build action=status` already
    // runs (no second implementation of the facts).
    //   * build_machine_facts_json: `{machine: {kaarneTests, ninja, gateLock{held,
    //     owner, ageSec, pidAlive, ...}, queued, concurrentPhases, webSlots, ...}}`
    //     -- exactly `build action=status`'s structuredContent. Releases
    //     deps.dispatch_mutex_held_by_caller around its reads (the process
    //     census, the gate-lock dir, ONE write-queue read); never calls deps.db.
    //   * build_job_verdict_json: a job row's verdict evidence -- {jobId, action,
    //     status, terminal, verdict, exitCode, doctestLines[] (the `[doctest] test
    //     cases:` / `Status:` lines), totalsLines[] (a webtest's node totals),
    //     webSummary, phases[{name,status,durationSec}]}; the line lists are empty
    //     until the row is terminal. Reads the job's log (a bounded scan) only for a
    //     row that recorded no doctestLines: call it unlocked.
    [[nodiscard]] nlohmann::json build_machine_facts_json(ToolDeps& deps);
    [[nodiscard]] nlohmann::json build_job_verdict_json(const Storage::BuildJobRow& row);

    // Cancels ONE build job (queued or running),
    // idempotent for an already-terminal one (a no-op success, never an
    // error — see this function's own definition in ToolsBuild.cpp for
    // why every caller listed below needs that). The ONE cancel path
    // every caller uses: action="cancel" itself, plus every session-
    // termination path that must not leave a job running/holding a slot
    // after its owning session is gone (cancel_build_jobs_for_session
    // below, which this function is the single-job primitive for).
    //
    // Every path that cannot rely on the job's OWN thread finishing it
    // (TIER 2: no live handle in THIS process -- the job ran in another
    // kaarne.exe, e.g. a session's nested stdio one that the session's own
    // stop/delete just killed; or the row is already terminal) also runs
    // that thread's gate-lock finalisation here:
    // Orchestrator::release_gate_lock_if_owned_by_dead_job (removes the
    // machine-wide lock dir only if owner.txt names THIS job and the pid it
    // names is dead). `reason` ("" = none) is recorded as summary.reason on
    // the cancelled row -- by the job thread itself when it is live here
    // (TIER 1, which then also sends no "finished" notification: the cancel
    // came from its session's own lifecycle), or stamped onto the row TIER 2
    // closed out.
    [[nodiscard]] std::expected<void, Error> cancel_build_job(
        Storage::WriteQueue& write_queue, const std::string& job_id, std::string_view reason = {});

    // Session lifecycle — cancels every queued|running
    // build_job row belonging to `session_id`. Called from the stop route
    // and orchestrator(action="stop") (a session being deliberately
    // stopped) and from drain_and_reap_sessions's own reap pass (a session
    // whose process already exited on its own) — see each call site's own
    // comment for why. Best-effort per job: a single job's cancel failing
    // (logged, never thrown) never stops this from attempting every other
    // job for the same session.
    // `reason` is passed to cancel_build_job for every job:
    // "session-deleted" from the delete paths, the default otherwise.
    inline constexpr std::string_view kBuildCancelReasonSessionEnded = "session-ended";
    inline constexpr std::string_view kBuildCancelReasonSessionDeleted = "session-deleted";
    void cancel_build_jobs_for_session(
        Storage::WriteQueue& write_queue, const std::string& session_id, std::string_view reason = kBuildCancelReasonSessionEnded);

    // STARTUP RECONCILE EXTENSION — Storage::reconcile_build_jobs_at_startup (run
    // earlier, against a raw pre-Server `db` local, Server.cpp) only ever
    // classifies 'running' rows; it deliberately leaves every 'queued' row
    // untouched (see that function's own header comment, BuildJobStore.
    // hpp, for why a 'queued' row surviving a restart has no PROCESS to
    // reconcile at all). What it DOES need after a restart is its QUEUE
    // POSITION rebuilt: this new kaarned process's own Orchestrator::
    // BuildJobScheduler starts with an empty in-memory FIFO, so without
    // this call every such row would sit at status='queued' forever,
    // invisible to the scheduler and never handed a slot by anything.
    // Called once from Server.cpp, AFTER `server` (and its write_queue())
    // exists — this function needs the same launcher-path/BuildProfile-
    // independent machinery run_build_job_in_background does (re-derived
    // from each row's own working_dir/action/targets_json, since a
    // surviving 'queued' row was never spawned and so never resolved any
    // of that itself). Re-enqueues every row list_queued_build_jobs
    // returns, in that function's own FIFO order (queued_at ASC), via the
    // exact same BuildJobScheduler::try_start_or_enqueue path handle_
    // build_run_action uses — a repo/class bucket with room starts rows
    // immediately, in order, up to whatever test_concurrency/build_
    // concurrency currently allows; the rest wait their turn exactly like
    // a freshly-submitted job would. Best-effort per row failure (a
    // storage error listing the rows) is logged, never fatal — same tier
    // as every other startup reconcile pass in Server.cpp.
    //
    // FIRST applies the
    // gate-lock stale rule (Orchestrator::reclaim_stale_gate_lock -- owner
    // pid dead AND no kaarne_tests.exe running) to resolve_gate_lock_dir(),
    // so a lock orphaned by a crashed daemon job or a dead manual runner
    // never wedges the re-enqueued test jobs below. A lock whose pid is
    // alive (e.g. an 'orphaned-alive' job's still-running child) is kept.
    void reconcile_queued_build_jobs_at_startup(Storage::WriteQueue& write_queue);

    // ----------------------------------------------------------------------
    // LIVE OUTPUT and
    // queue reasons, shared by the `build` tool (status/wait `lastLines`,
    // `queueReason`) and ApiRoutes.cpp (GET /api/build-jobs/:id/log, the
    // dashboard build panels). Every string these return is valid UTF-8
    // (invalid bytes -> U+FFFD), so a JSON dump of it can never throw.
    // ----------------------------------------------------------------------
    inline constexpr std::size_t kBuildLastLinesMax = 40;
    inline constexpr std::size_t kBuildLastLinesMaxLineBytes = 1024;
    inline constexpr std::size_t kBuildLastLinesMaxTotalBytes = 8192;
    inline constexpr std::size_t kBuildLogRangeMaxBytes = 64 * 1024;

    struct BuildLogTail
    {
        std::vector<std::string> lines; // oldest first, at most max_lines, each <= max_line_bytes (+ an ellipsis)
        std::uint64_t size = 0;         // the log file's size when read (0 = missing)
        bool truncated = false;         // older output exists that `lines` does not show
    };

    // The last `max_lines` lines of `log_path` (a trailing partial line --
    // output still being written -- counts as a line), each capped at
    // `max_line_bytes`, the whole set capped at `max_total_bytes` (oldest
    // dropped first). Reads at most the last 64 KiB of the file, never the
    // whole thing. A missing/unreadable file is an empty result.
    [[nodiscard]] BuildLogTail read_build_log_tail(
        const std::filesystem::path& log_path, std::size_t max_lines = kBuildLastLinesMax,
        std::size_t max_line_bytes = kBuildLastLinesMaxLineBytes, std::size_t max_total_bytes = kBuildLastLinesMaxTotalBytes);

    struct BuildLogRange
    {
        std::string text;       // valid UTF-8
        std::uint64_t since = 0; // the offset actually read from (clamped to size)
        std::uint64_t next = 0;  // pass back as `since` on the next poll
        std::uint64_t size = 0;  // the log file's size when read
    };

    // Bytes [since, since+max_bytes) of `log_path`, clamped to the file.
    // Unless `final`, a UTF-8 sequence split by the cut is held back (it
    // arrives whole on the next poll) -- `next` counts raw file bytes.
    [[nodiscard]] BuildLogRange read_build_log_range(
        const std::filesystem::path& log_path, std::uint64_t since, std::size_t max_bytes = kBuildLogRangeMaxBytes, bool final = false);

    // Why a 'queued' row is not running yet, or nullopt (not queued / no
    // known reason). `queue_position` is the caller's own BuildJobScheduler
    // position for the row (0 = not in this process's FIFO). A top-level
    // test|all row whose FIFO position is 0 is waiting on the gate lock
    // when resolve_gate_lock_dir() exists and is not its own:
    // "manual gate lock held by <owner.txt>" (or "gate lock held by daemon
    // job ..." when another job holds it).
    [[nodiscard]] std::optional<std::string> build_job_queue_reason(const Storage::BuildJobRow& row, int queue_position);

    // A RUNNING test job's case counter, read from its own log
    // (`[n/total] <case>` lines kaarne_tests.exe prints at each case start,
    // parsed incrementally by BuildJobRegistry::poll_case_progress), plus
    // the phase ETA: median seconds PER CASE x the cases still to run. The
    // ETA history stores whole-job seconds and each phase's durationSec +
    // case total (summary.phases), NOT per-case durations, so the per-case
    // figure is derived from that phase-level history (recent SUCCEEDED
    // phased test rows: phase durationSec / phase case total, median).
    // `reported` is false until the first counter line of the current phase
    // (or when the row is not a running test job); phase_eta_sec is nullopt
    // without history.
    struct BuildCaseProgress
    {
        bool reported = false;
        std::string phase; // "concurrent" | "exclusive" | "" (unknown / whole-suite)
        int cases_done = 0;
        int cases_total = 0;
        std::optional<int> phase_eta_sec;
    };
    [[nodiscard]] bool build_job_reports_case_progress(const Storage::BuildJobRow& row);
    // Median seconds per case of `phase` over the succeeded phased test rows
    // in `history` (nullopt: no usable row, or an empty phase name).
    [[nodiscard]] std::optional<double> build_history_per_case_sec(const std::vector<Storage::BuildJobRow>& history, std::string_view phase);
    // `load_history` is called only when a counter exists and an ETA can be
    // computed (it may hit the DB); pass an empty function to skip the ETA.
    [[nodiscard]] BuildCaseProgress build_job_case_progress(
        const Storage::BuildJobRow& row, const std::function<std::vector<Storage::BuildJobRow>()>& load_history);

    // Whether a job of this shape takes the machine-wide gate lock: a
    // top-level (attempt_of empty) `test` or `all` job -- both run the test
    // suite. Its rerun children run under the parent's lock.
    [[nodiscard]] bool build_job_takes_gate_lock(std::string_view action, std::string_view attempt_of);

    // Whether a job of this action waits on the machine-wide BUILD ETIQUETTE
    // conditions (ninja.exe count / a running test binary): build, test and all.
    // Never `configure`, and never `webtest` (Node only; a
    // scope=browser webtest has its own one-way browser-bucket rule inside
    // run_web_test_job -- see browser_webtest_etiquette_reason).
    [[nodiscard]] bool build_job_needs_etiquette_check(std::string_view action);

    // The build tool's child processes
    // as argvs (Platform/Process.hpp); the job runner adds cwd and the ENV
    // RULE environment. Exported so tests/command_spec_test.cpp pins the
    // Windows lines byte-for-byte against the hand-quoted strings they replaced.
    //   * the launcher (kaarne-build.bat/.sh) for `action` under the script
    //     host; `all` = configure && build [targets] && test (never the
    //     launcher's own `all` mode). Windows: cmd.exe /c
    //     "<launcher> <mode> [targets]", the old quote_arg convention.
    //   * a gate rerun: the resolved profile.test line verbatim, plus
    //     `"-tc=<pattern>"` as one always-quoted token when `tc_pattern` is set.
    //   * `desktop` = Target runs ONLY the launcher's `desktop`
    //     mode (action=build, targets=["desktop"], the profile's `desktop`
    //     block); AfterAll appends `desktop optional` to the `all` chain (the
    //     profile's desktop.inAll) -- a missing cargo then skips, exit 0.
    enum class BuildDesktopStep
    {
        None,
        Target,
        AfterAll,
    };
    [[nodiscard]] Platform::CommandSpec build_job_launcher_command(const std::filesystem::path& launcher_path, std::string_view action,
        const std::vector<std::string>& targets = {}, BuildDesktopStep desktop = BuildDesktopStep::None);
    [[nodiscard]] Platform::CommandSpec build_job_rerun_command(
        const std::string& resolved_test_command, std::optional<std::string_view> tc_pattern = std::nullopt);

    // ----------------------------------------------------------------------
    // Test
    // seams for the machine-wide etiquette wait (ToolsBuild.cpp's own
    // wait_for_build_etiquette/check_build_etiquette). Same conventions as
    // BuildJobRegistry.hpp's own gate_lock_poll_interval()/
    // gate_lock_test_image_name() seams: a value/name of "" or <= 0 (the
    // default) restores production behavior byte-for-byte, so no existing
    // caller needs to know these exist.
    // ----------------------------------------------------------------------

    // 30 s in production -- a test seam shortens it so a collision test doesn't
    // sleep 30 s per re-check.
    [[nodiscard]] std::chrono::milliseconds build_etiquette_poll_interval();
    void set_build_etiquette_poll_interval_for_test(std::chrono::milliseconds interval);

    // The image name check_build_etiquette's own ninja-busy check counts
    // machine-wide -- "ninja.exe" in production. There is no reliable,
    // portable way to fake a Toolhelp snapshot itself, so a test overrides
    // this to a stand-in name and spawns REAL processes under it instead of
    // depending on an actual ninja binary or a real concurrent compile
    // elsewhere on the machine.
    [[nodiscard]] std::string ninja_process_image_name();
    void set_ninja_process_image_name_for_test(std::string name);

    // The machine-wide process list check_build_etiquette reads (production:
    // Orchestrator::enumerate_machine_processes(), a Toolhelp snapshot). A
    // test installs a fixed list so a "kaarne_tests.exe is running" machine
    // needs no real stand-in process; an empty function restores production.
    // Process-global: hold it for one case and restore it (RAII).
    void set_etiquette_machine_processes_for_test(std::function<std::vector<Orchestrator::TrackedProcess>()> snapshot);

    // ----------------------------------------------------------------------
    // The third BUILD ETIQUETTE
    // condition: load that does NOT come through the build tool. A build|test|all job queues (never refuses; the
    // wait is re-checked every build_etiquette_poll_interval(), 30 s) while
    //   * machine CPU has stayed above kForeignLoadCpuPercent for foreign_load_hysteresis() (30 s) -- a brief
    //     spike never queues anything; samples taken while a ninja or the test binary runs do not count (that CPU
    //     is the build tool's own and finite, and the ninja/kaarne_tests rules already govern it); or
    //   * more than kForeignLoadNodeProcesses node.exe run machine-wide (a flood of burner processes).
    // The queueReason names it ("BUILD ETIQUETTE: machine CPU 97 % (foreign load)"); `build action=status` shows
    // machine.cpuPct / machine.nodeProcesses (+ machine.foreignLoad) so a lead sees the same numbers.
    // ----------------------------------------------------------------------
    inline constexpr int kForeignLoadCpuPercent = 85;
    inline constexpr int kForeignLoadNodeProcesses = 40;

    // The hysteresis state, pure (no clock of its own): feed it `high` per sample.
    class SustainedLoadTracker
    {
    public:
        using Clock = std::chrono::steady_clock;
        void update(bool high, Clock::time_point now)
        {
            if (!high)
            {
                high_since_.reset();
            }
            else if (!high_since_)
            {
                high_since_ = now;
            }
        }
        // True once `high` has held, uninterrupted, for at least `hysteresis`.
        [[nodiscard]] bool sustained(Clock::time_point now, std::chrono::milliseconds hysteresis) const
        {
            return high_since_ && now - *high_since_ >= hysteresis;
        }

    private:
        std::optional<Clock::time_point> high_since_;
    };

    // What one look at the machine reads. `cpu_pct` is nullopt before a second CPU sample exists.
    struct MachineLoad
    {
        std::optional<int> cpu_pct;
        int node_processes = 0;
    };
    struct MachineLoadStatus
    {
        std::optional<int> cpu_pct;
        int node_processes = 0;
        bool cpu_sustained = false; // above the threshold for the whole hysteresis, on non-build-tool load
        bool node_flood = false;    // node_processes > kForeignLoadNodeProcesses
    };
    // The current reading (production: a background sampler every 5 s, started on first use; a call refreshes
    // it when older than 2 s).
    [[nodiscard]] MachineLoadStatus machine_load_status();
    // A test installs the machine's reading (and so bypasses the real CPU read, the census and the sampler
    // thread); an empty function restores production. Process-global: hold it for one case (RAII).
    void set_machine_load_for_test(std::function<MachineLoad()> reading);
    // A test scripts Platform::machine_cpu_times() (nullopt = the OS cannot say) on the production
    // path -- the process census still runs (pin it with set_etiquette_machine_processes_for_test), the 2 s refresh
    // spacing is lifted and the background sampler stands down. Empty restores the real read. Hold for one case.
    void set_machine_cpu_times_for_test(std::function<std::optional<Platform::CpuTimes>()> read);
    // 30 s in production; a test seam changes it (< 0 restores 30 s; 0 = a single high sample counts).
    [[nodiscard]] std::chrono::milliseconds foreign_load_hysteresis();
    void set_foreign_load_hysteresis_for_test(std::chrono::milliseconds hysteresis);
    // "BUILD ETIQUETTE: machine CPU 97 % (foreign load)" / "BUILD ETIQUETTE: 45 node.exe running machine-wide (> 40; foreign load)".
    [[nodiscard]] std::string foreign_cpu_etiquette_reason(int cpu_pct);
    [[nodiscard]] std::string foreign_node_etiquette_reason(int node_processes);

    // BUILD ETIQUETTE, browser bucket: the queueReason of a
    // browser-scope webtest job held back while a test binary runs anywhere
    // on the machine -- "BUILD ETIQUETTE: browser webtest waits --
    // <test image> already running (pid <p>)". ONE-WAY: a running browser job
    // never holds back a gate (the symmetric rule is an open question).
    [[nodiscard]] std::string browser_webtest_etiquette_reason(long long test_pid);

    // The browser-scope webtest job's footprint: every
    // browser_footprint_sample_interval() (2 s) the job thread reads the
    // members of the job's own recorded process tree (the Job Object every
    // build-job child is created in -- AgentProcess::job_members(); nothing
    // it starts can escape it) and keeps the peaks. `peak_browser` counts the
    // members whose image basename, case-insensitively and with or without a
    // trailing ".exe", is node, msedge, chrome or chromium (Node's test
    // runner + its per-file children, and the headless browser with all of
    // its renderer/GPU/utility processes); `peak_tree` counts every member
    // (cmd.exe, conhost.exe ... included). Both 0 when never sampled.
    struct BrowserFootprint
    {
        int peak_browser = 0;
        int peak_tree = 0;
        int samples = 0;
    };
    [[nodiscard]] bool is_browser_footprint_image(std::string_view image);
    // Folds one sample (the tree's members right now) into `footprint`.
    void record_browser_footprint_sample(BrowserFootprint& footprint, const std::vector<Orchestrator::TrackedProcess>& members);
    // 2 s in production; a test seam shortens it (<= 0 restores 2 s).
    [[nodiscard]] std::chrono::milliseconds browser_footprint_sample_interval();
    void set_browser_footprint_sample_interval_for_test(std::chrono::milliseconds interval);
    // Replaces the per-sample read of the job's tree (production: the job's
    // own AgentProcess::job_members(); a FakeProcess has none). An empty
    // function restores production. Process-global: RAII per case.
    void set_browser_footprint_sampler_for_test(std::function<std::vector<Orchestrator::TrackedProcess>()> sampler);

    // bytes as whole MB, rounded up
    // (a nonzero peak never reads 0).
    [[nodiscard]] long long bytes_to_mb_ceil(std::uint64_t bytes);
    // summary.memory / a phase's `memory`: the job tree's commit record from
    // its Job Object. Measured: {"supported": true, "peakProcessCommitMb",
    // "peakJobCommitMb", "limitProcessMb", "limitJobMb"} (a limit is null when
    // none is set on the job). Not measured (POSIX, no job tracker, a fake):
    // {"supported": false}.
    [[nodiscard]] nlohmann::json job_memory_summary_json(const Orchestrator::JobMemoryUsage& usage);
    // summary.memoryLimit: the FIRST limit hit of `usage` (precondition: one
    // exists) -- {"hit": "process"|"job", "pid", "image" ("" when the process
    // was already gone), "limitMb" (the limit that was hit),
    // "peakProcessCommitMb", "peakJobCommitMb"}.
    [[nodiscard]] nlohmann::json memory_limit_hit_json(const Orchestrator::JobMemoryUsage& usage, const std::string& image);

    // The length budget (default 34 chars) a
    // build job's build-root TEMP dir (build_root()/tmp/<short id>/tmp)
    // must fit before a test/all job's TEMP/TMP move there; a hermetic
    // TempDir build root is always longer, so a test raises it to reach
    // that branch. 0 restores the default. Process-global: exclusive only.
    void set_build_job_temp_max_chars_for_test(std::size_t max_chars);

    // Test seams,
    // process-global (exclusive cases only). `hook` (null = none) runs on the
    // job thread of a scope=quick|touched job right after its attestation
    // step, before the row's finishing write: a test parks the thread there
    // to stand in for a job thread that never finishes.
    void set_post_attestation_hook_for_test(std::function<void(const std::string& job_id)> hook);
    // How long `build cancel` lets a job with no live process close its own
    // row before it closes the row and frees the gate lock itself (0 = 15 s).
    void set_cancel_settle_bound_for_test(std::chrono::milliseconds bound);
    // How long a daemon gate-lock owner.txt must stay unchanged, with the
    // job's row running and its last child gone, before a waiter fails that
    // row (host-job-stalled) and frees the lock (0 = 300 s).
    void set_stalled_job_lock_bound_for_test(std::chrono::milliseconds bound);

    // The desktop phase's cargo log
    // verdict, exposed so a unit test can pin the parser directly (its
    // definition, in ToolsBuild.cpp, is otherwise anonymous). Pure: no
    // process, no filesystem.
    namespace detail
    {
        // Sums cargo's `test result: ok. 3 passed; 0 failed; 1 ignored; ...`
        // lines (one per crate/target) and collects `test <name> ... FAILED`
        // names. result_lines == 0 means the log carried no totals at all
        // (a compile error, or garbage) -- no verdict, not a green one.
        struct CargoTestParse
        {
            int passed = 0;
            int failed = 0;
            int ignored = 0;
            int result_lines = 0;
            std::vector<std::string> failing_tests;
        };

        [[nodiscard]] CargoTestParse parse_cargo_test_output(const std::string& text);

        // The per-scenario half of
        // a `build action=webtest scope=browser` summary, exposed so a unit test
        // can feed a recorded log (tests/fixtures/browser_summary/) straight to
        // it. Pure: text in, rows out.
        //
        // One row per DISTINCT top-level scenario name (the spec reporter's
        // column-0 result lines; first-seen order; the same name in several
        // files/runs aggregates). The rows are bounded by kBrowserScenariosMax
        // so the summary stays small; a run with more distinct scenarios keeps
        // the first kBrowserScenariosMax and SAYS SO: `total` counts every
        // distinct name, `omitted` those left out, `omitted_failing` those of
        // them with a failure (never silently dropped -- the summary reports
        // `scenariosTruncated` / `scenariosTotal` / `scenariosOmitted`).
        struct BrowserScenario
        {
            std::string name;
            int pass = 0;
            int fail = 0;
            int skipped = 0;
        };

        struct BrowserScenarioParse
        {
            std::vector<BrowserScenario> scenarios; // at most kBrowserScenariosMax rows
            std::size_t total = 0;                  // distinct names seen, rows kept or not
            std::size_t omitted = 0;                // distinct names past the cap
            std::size_t omitted_failing = 0;        // of those, how many had a failure
            bool no_browser_skip = false;
        };

        inline constexpr std::size_t kBrowserScenariosMax = 1000;

        [[nodiscard]] BrowserScenarioParse parse_browser_scenarios(const std::string& text);

        // The summary keys: `scenarios[{name,pass,fail,skipped}]` plus
        // `scenariosTotal`, `scenariosTruncated` and (only when truncated)
        // `scenariosOmitted`, `scenariosOmittedFailing`.
        [[nodiscard]] nlohmann::json browser_scenarios_summary(const BrowserScenarioParse& parse);

        // The closing line the browser runner prints
        // (web/tools/browserTouched.mjs): a whole line
        // `browserTouched: teardown survivors: N`. Returns the N of the LAST such
        // line, or nullopt when the log has none (or N does not fit an int). Pure;
        // it feeds summary.teardownSurvivors and never touches a verdict.
        [[nodiscard]] std::optional<int> parse_teardown_survivors(const std::string& text);
    } // namespace detail
} // namespace kaarne::Mcp::Tools
