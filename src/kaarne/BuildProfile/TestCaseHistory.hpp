// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The job-end half of the per-case test history:
// parse a finished build job's OWN log into one row per test case and hand the
// rows to Storage/TestCaseHistoryStore through the WriteQueue.
//
// THE PARSER (TestCaseLogParser, pure, streaming, line at a time). A job log
// is split into SEGMENTS by the daemon's own column-0 step banners (prefix
// "Kaarne: " -- DaemonBanner.hpp):
//   <prefix>GATE-WEB phase "web" ...           -> a node segment, phase "web"
//   <prefix>webtest [scope=browser] ...        -> a node segment, "web"/"browser"
//   <prefix>GATE-SLICES phase i/n "<name>" ... -> a doctest segment, phase <name>
//                                                (the "... SKIPPED --" line is not one)
//   (none / a doctest prelude after a web run) -> a doctest segment, the default phase
// A banner only opens a segment where the daemon could have written it: a web
// banner only as the log's first segment, a GATE-SLICES banner only with a
// higher phase index than the last one and only once the current segment is
// CLOSED (every top-level case it announced has finished / the web totals were
// printed) -- so a failing test that dumps a job log of its own into this one
// never re-segments it.
//
// Doctest segments (Kaarne's `kaarne_tests.exe -d` output):
//   * a case is announced by the top-level `[n/total] <name>` counter
//     (tests/support/case_progress.hpp) -- the first counter after a doctest
//     prelude fixes the plan's total, later ones count only with that total and
//     a rising n (the TopLevelDoctestSummaryTracker rule), so a nested child
//     suite's own counters and case blocks inside a test's output are ignored;
//   * a case's result is its header block (`<path>(<line>):` after a `===`
//     separator, then `TEST CASE:  <name>`) and its `<seconds> s: <name>`
//     duration line; any `<path>(<line>): ERROR:` / `FATAL ERROR:` line inside
//     the case's own block makes it `fail`, as does a following
//     `Test case exceeded time limit` / `Should have failed` line;
//   * a case announced but never finished (a crash, a killed hang, a cancel)
//     is `incomplete` at the end of its segment;
//   * sharded logs: a `[sK] ` line prefix demultiplexes each shard's own
//     stream (its own prelude / counters / blocks); the merged column-0 counter
//     is then not a case source.
//   * a log with no counters at all (an old suite) takes every header/duration
//     pair as-is.
// Node segments (`node --test --test-reporter=spec`): every column-0
// `<check> name (Xms)` is pass, `<cross> ...` fail, a `# SKIP` / `# TODO`
// directive skip; after the `duration_ms` totals line the "failing tests"
// tail only fills in a failed case's `test at <file>:<line>` location, never
// a second row.
// Bounded: at most `max_rows` rows (the rest dropped, `truncated` set), lines
// capped at kTestCaseLogLineBytesMax, names/files UTF-8-sanitized and capped.
//
// THE INGEST (ingest_build_job_test_cases): for a finished `test` / `all` /
// `webtest` job -- and its gate-rerun children -- read the build_job row, parse
// its log file, record the rows (one idempotent transaction per job, via
// WriteQueue::submit). Called by ToolsBuild.cpp's job threads AFTER the
// verdict and the attestation are written and AFTER the gate lock and the
// scheduler slot are released; it never touches build_job or gate_attestation,
// never takes a lock, and never throws: any failure is one std::cerr line and
// the job ends exactly as it would have without it.
//
// RETENTION: test_history_retention_days -- env
// KAARNE_TEST_HISTORY_RETENTION_DAYS > config.json "test_history_retention_days"
// > 90. A plain non-negative integer; 0 = the ledger is OFF (no ingest, no
// purge); a present-but-unparseable value is treated as unset.
// maybe_purge_test_case_history deletes whole jobs older than that, at most
// once per kTestHistoryPurgeInterval per process, one job per WriteQueue
// submit (other writers interleave), bounded per pass -- never inside an
// ingest.

#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Storage/TestCaseHistoryStore.hpp"

#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    class WriteQueue;
}

namespace kaarne::Build
{
    inline constexpr std::size_t kTestCaseRowsMaxPerJob = 20000;
    inline constexpr std::size_t kTestCaseLogLineBytesMax = 16384;
    inline constexpr std::size_t kTestCaseNameBytesMax = 1024;
    inline constexpr std::size_t kTestCaseFileBytesMax = 512;

    struct TestCaseLogParse
    {
        std::vector<Storage::TestCaseResult> rows; // in log order (seq is assigned on write)
        bool truncated = false;                    // more than max_rows cases were seen
    };

    class TestCaseLogParser
    {
    public:
        explicit TestCaseLogParser(std::string default_phase = "suite", std::size_t max_rows = kTestCaseRowsMaxPerJob);
        ~TestCaseLogParser();
        TestCaseLogParser(const TestCaseLogParser&) = delete;
        TestCaseLogParser& operator=(const TestCaseLogParser&) = delete;

        // Any chunking; a line is complete at its '\n' (a trailing '\r' is dropped).
        void feed(std::string_view chunk);
        // Flushes a last unterminated line and closes the open segment.
        [[nodiscard]] TestCaseLogParse finish();

    private:
        struct State;
        std::unique_ptr<State> state_;
    };

    [[nodiscard]] TestCaseLogParse parse_test_case_log_text(
        std::string_view text, std::string default_phase = "suite", std::size_t max_rows = kTestCaseRowsMaxPerJob);

    // Streams the file (never held whole). Error = it could not be opened.
    [[nodiscard]] std::expected<TestCaseLogParse, Error> parse_test_case_log_file(
        const std::filesystem::path& path, std::string default_phase = "suite", std::size_t max_rows = kTestCaseRowsMaxPerJob);

    inline constexpr int kDefaultTestHistoryRetentionDays = 90;
    inline constexpr int kMaxTestHistoryRetentionDays = 36500;
    [[nodiscard]] std::string test_history_retention_days_env_var_name(); // KAARNE_TEST_HISTORY_RETENTION_DAYS
    [[nodiscard]] std::string test_history_retention_days_config_key();   // "test_history_retention_days"
    struct TestHistoryRetentionResolution
    {
        int days = kDefaultTestHistoryRetentionDays;
        Orchestrator::RootSource source = Orchestrator::RootSource::Default;
    };
    [[nodiscard]] TestHistoryRetentionResolution resolve_test_history_retention_days();

    struct TestCaseIngestReport
    {
        std::string job_id;
        bool ingested = false;
        std::size_t rows = 0;
        bool truncated = false;
        std::string error; // "" = none; set when nothing was recorded for this job
    };

    // The job-end entry point (see the header comment). `scope` = "" | quick |
    // touched | browser, recorded on the ingest row. Ingests `job_id` and then
    // each of its gate-rerun children; returns one report per job attempted
    // (empty when the ledger is off or the job is not a test-class job).
    // noexcept: nothing escapes into the job thread.
    [[nodiscard]] std::vector<TestCaseIngestReport> ingest_build_job_test_cases(
        Storage::WriteQueue& write_queue, const std::string& job_id, const std::string& scope) noexcept;

    inline constexpr std::chrono::hours kTestHistoryPurgeInterval{6};
    inline constexpr int kTestHistoryPurgeMaxJobsPerPass = 200;

    // Throttled retention pass (see the header comment); noexcept. Returns the
    // number of jobs deleted by THIS call (0 when throttled / off / nothing).
    int maybe_purge_test_case_history(Storage::WriteQueue& write_queue) noexcept;

    // Unthrottled: one bounded pass at `days`, one job per submit. Tests.
    [[nodiscard]] std::expected<int, Error> purge_test_case_history_pass(
        Storage::WriteQueue& write_queue, int days, int max_jobs = kTestHistoryPurgeMaxJobsPerPass);
} // namespace kaarne::Build
