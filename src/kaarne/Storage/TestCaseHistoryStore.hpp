// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The per-case test history, tables
// test_case_ingest / test_case_text / test_case_result and the readable view
// test_case_history (schema v111, Schema.cpp's kTestCaseHistoryDdl).
//
// One INGEST per build job: the job's tip sha / action / scope / verdict
// snapshot plus the parsed counts, and one RESULT row per test case the job's
// log shows (phase, case name, file:line, outcome, duration). Written once at
// job end by BuildProfile/TestCaseHistory (ingest_build_job_test_cases), which
// parses the job's own log and hands the rows here through the WriteQueue.
// Strings that repeat in every run (phase, case name, file) are interned in
// test_case_text; a result row holds ids only.
//
// Idempotent: record_test_case_results replaces any earlier ingest of the same
// job_id in ONE transaction (its rows first), so a re-run of the ingest -- or
// retry_on_busy re-running the whole function -- leaves exactly one copy.
// Retention: purge_test_case_history deletes whole jobs (oldest first, bounded
// per call) whose ingested_at is older than the cutoff. Interned strings are
// never deleted (a few thousand distinct case names).
//
// Connection-agnostic, like every other Storage store: writers call it from
// inside WriteQueue::submit, readers on any connection.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // The stored outcome codes (test_case_result.outcome); the view spells
    // them pass / fail / incomplete / skip.
    enum class TestCaseOutcome : int
    {
        Pass = 0,
        Fail = 1,
        // Started (the suite announced it) but never finished: a crash, a
        // hang that was killed, a cancel, a watchdog abort.
        Incomplete = 2,
        // A web (node --test) case reported as skipped / todo.
        Skip = 3,
    };

    [[nodiscard]] std::string_view to_string(TestCaseOutcome outcome);
    // "pass" | "fail" | "incomplete" | "skip" -> the outcome; anything else nullopt.
    [[nodiscard]] std::optional<TestCaseOutcome> parse_test_case_outcome(std::string_view text);

    struct TestCaseResult
    {
        std::int64_t seq = 0;          // 0-based order within the job (assigned on write, filled on read)
        std::string phase;             // "web" | "concurrent" | "exclusive" | "quick" | "touched-exclusive" | "suite" | "rerun" | ...
        std::string name;              // the case name, verbatim
        std::string file;              // "" = unknown (a passing web case, a case that died before its header)
        std::optional<int> line;       // the TEST_CASE's declaration line (doctest) / "test at" line (web), when known
        TestCaseOutcome outcome = TestCaseOutcome::Pass;
        std::optional<std::int64_t> micros; // duration; nullopt for an incomplete case
    };

    struct TestCaseIngestDraft
    {
        std::string job_id;     // required
        std::string attempt_of; // "" = a top-level job; else the parent job of a gate rerun
        std::optional<std::int64_t> repo_id;
        std::string head_sha;   // the job's tip (build_job.head_sha)
        std::string action;     // required: test | all | webtest
        std::string scope;      // "" = none; quick | touched (scoped test) | browser (webtest)
        std::string verdict;    // the job's verdict when ingested ("" = none)
        std::uint64_t log_bytes = 0;
        bool truncated = false; // the parser stopped at its per-job row cap
        // "" = now. Tests set an old ISO-8601 UTC stamp to exercise retention.
        std::string ingested_at;
    };

    struct TestCaseIngestRow
    {
        std::int64_t id = 0;
        std::string job_id;
        std::string attempt_of;
        std::optional<std::int64_t> repo_id;
        std::string head_sha;
        std::string action;
        std::string scope;
        std::string verdict;
        std::string ingested_at; // ISO-8601 UTC, 'Z'
        std::int64_t log_bytes = 0;
        std::int64_t cases = 0;
        std::int64_t failed = 0;
        std::int64_t incomplete = 0;
        std::int64_t skipped = 0;
        bool truncated = false;
    };

    // Replaces any previous ingest of draft.job_id with this one -- the ingest
    // row plus every result, `seq` = the index in `results` -- in ONE
    // transaction. Refuses (Error, nothing written) an empty job_id/action, a
    // result with an empty phase or name, or a negative line/duration.
    [[nodiscard]] std::expected<TestCaseIngestRow, Error> record_test_case_results(
        Database& db, const TestCaseIngestDraft& draft, std::span<const TestCaseResult> results);

    [[nodiscard]] std::expected<std::optional<TestCaseIngestRow>, Error> get_test_case_ingest(Database& db, std::string_view job_id);

    struct TestCaseResultQuery
    {
        std::optional<TestCaseOutcome> outcome; // nullopt = every outcome
        bool not_passing = false;               // true = fail + incomplete only (wins over `outcome`)
        std::string phase;                      // "" = every phase
        int limit = 500;                        // clamped to [1, kTestCaseResultPageMax]
        int offset = 0;                         // clamped to >= 0
    };

    inline constexpr int kTestCaseResultPageMax = 5000;

    struct TestCaseResultPage
    {
        std::vector<TestCaseResult> rows; // in seq order
        std::int64_t total = 0;           // rows matching the filter, ignoring limit/offset
    };

    // An unknown job (never ingested, or purged) is an empty page, not an Error.
    [[nodiscard]] std::expected<TestCaseResultPage, Error> list_test_case_results(
        Database& db, std::string_view job_id, const TestCaseResultQuery& query);

    // Retention: deletes up to `max_jobs` (>= 1) whole ingests -- their result
    // rows, then the ingest rows -- whose ingested_at is older than `days`
    // days before now, oldest first, in one transaction. Returns how many
    // ingests it deleted (0 = nothing left to purge). `days` <= 0 deletes
    // nothing.
    [[nodiscard]] std::expected<int, Error> purge_test_case_history(Database& db, int days, int max_jobs);

    // The gate-rerun children of `parent_job_id` (build_job.attempt_of), oldest
    // first -- the ingest of a parent job ingests these too.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_build_job_attempt_ids(Database& db, std::string_view parent_job_id);
} // namespace kaarne::Storage
