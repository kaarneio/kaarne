// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/TestCaseHistoryJson.hpp"

#include <algorithm>

namespace kaarne::Mcp
{
    namespace
    {
        [[nodiscard]] nlohmann::json text_or_null(const std::string& text)
        {
            return text.empty() ? nlohmann::json(nullptr) : nlohmann::json(text);
        }
    } // namespace

    nlohmann::json test_case_ingest_json(const Storage::TestCaseIngestRow& ingest)
    {
        const std::int64_t passed = std::max<std::int64_t>(0, ingest.cases - ingest.failed - ingest.incomplete - ingest.skipped);
        return nlohmann::json{
            {"jobId", ingest.job_id},
            {"attemptOf", text_or_null(ingest.attempt_of)},
            {"headSha", text_or_null(ingest.head_sha)},
            {"action", ingest.action},
            {"scope", text_or_null(ingest.scope)},
            {"verdict", text_or_null(ingest.verdict)},
            {"ingestedAt", ingest.ingested_at},
            {"logBytes", ingest.log_bytes},
            {"cases", ingest.cases},
            {"passed", passed},
            {"failed", ingest.failed},
            {"incomplete", ingest.incomplete},
            {"skipped", ingest.skipped},
            {"truncated", ingest.truncated},
        };
    }

    nlohmann::json test_case_result_json(const Storage::TestCaseResult& result)
    {
        return nlohmann::json{
            {"seq", result.seq},
            {"phase", result.phase},
            {"name", result.name},
            {"file", text_or_null(result.file)},
            {"line", result.line ? nlohmann::json(*result.line) : nlohmann::json(nullptr)},
            {"status", std::string(Storage::to_string(result.outcome))},
            {"seconds", result.micros ? nlohmann::json(static_cast<double>(*result.micros) / 1e6) : nlohmann::json(nullptr)},
        };
    }

    std::expected<nlohmann::json, Error> build_job_cases_section_json(Storage::Database& db, const std::string& job_id, int max_not_passing)
    {
        auto ingest = Storage::get_test_case_ingest(db, job_id);
        if (!ingest)
        {
            return std::unexpected(ingest.error());
        }
        if (!*ingest)
        {
            return nlohmann::json{
                {"ingested", false},
                {"note", "no per-case rows for this job: not a test/all/webtest job, not finished (or still ingesting), the ledger is off "
                         "(test_history_retention_days = 0), or purged by retention"},
            };
        }
        nlohmann::json out = test_case_ingest_json(**ingest);
        out["ingested"] = true;
        auto not_passing = Storage::list_test_case_results(
            db, job_id, Storage::TestCaseResultQuery{.not_passing = true, .limit = std::max(1, max_not_passing), .offset = 0});
        if (!not_passing)
        {
            return std::unexpected(not_passing.error());
        }
        nlohmann::json rows = nlohmann::json::array();
        for (const auto& row : not_passing->rows)
        {
            rows.push_back(test_case_result_json(row));
        }
        out["notPassing"] = std::move(rows);
        out["notPassingTotal"] = not_passing->total;
        out["route"] = "/api/build-jobs/" + job_id + "/cases";
        return out;
    }
} // namespace kaarne::Mcp
