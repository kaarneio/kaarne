// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The one JSON shape of the per-case test history
// (Storage/TestCaseHistoryStore), shared by GET /api/build-jobs/:id/cases
// (ApiRoutes.cpp) and `build action=status fields=["cases"]` (ToolsBuild.cpp).
//
//   ingest: {jobId, attemptOf, headSha, action, scope, verdict, ingestedAt,
//            logBytes, cases, passed, failed, incomplete, skipped, truncated}
//   case:   {seq, phase, name, file, line, status, seconds}
// `file`/`line`/`seconds` are null when unknown; `status` is pass | fail |
// incomplete | skip.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/TestCaseHistoryStore.hpp"

#include <nlohmann/json.hpp>

#include <expected>
#include <string>

namespace kaarne::Mcp
{
    [[nodiscard]] nlohmann::json test_case_ingest_json(const Storage::TestCaseIngestRow& ingest);
    [[nodiscard]] nlohmann::json test_case_result_json(const Storage::TestCaseResult& result);

    // The build tool's `fields=["cases"]` section: {ingested: false, note} for
    // a job with no ingest (not a test job, not finished/ingested yet, the
    // ledger off, or purged); otherwise the ingest plus up to
    // `max_not_passing` fail/incomplete cases (`notPassing`,
    // `notPassingTotal`) and the route that pages the full list.
    [[nodiscard]] std::expected<nlohmann::json, Error> build_job_cases_section_json(
        Storage::Database& db, const std::string& job_id, int max_not_passing = 50);
} // namespace kaarne::Mcp
