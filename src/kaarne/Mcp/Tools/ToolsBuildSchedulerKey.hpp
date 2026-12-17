// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The ONE function that maps a build_job row to its BuildJobScheduler
// (class, bucket key). ToolsBuild.cpp (submit, status, cancel, restart
// re-enqueue) and ApiRoutes.cpp (GET /api/build-jobs* `queuePosition`) both call
// it, so a position shown over HTTP and one shown by the `build` tool can never
// disagree again. Before this, ApiRoutes.cpp kept a hand-copied twin that knew
// the "|scoped" bucket but not the webtest class, the constant
// "web" bucket, or the "|browser" suffix.
//
// Buckets (docs/build-test-scopes.md):
//   scoped test job (scope=quick|touched)  "w:<normalized worktree>|scoped"
//   webtest                                "web"   (+ "|browser" for scope=browser)
//   anything else                          "r:<repo_id>" | "w:<normalized worktree>"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "kaarne/Orchestrator/BuildJobScheduler.hpp"

namespace kaarne::Storage
{
    struct BuildJobRow;
}

namespace kaarne::Mcp::Tools::SchedulerKey
{
    // The row string a `webtest scope="browser"` job carries on targets_json.
    inline constexpr std::string_view kWebScopeBrowserTarget = "scope=browser";
    // A `webtest` job's bucket is this constant (one machine-wide web cap).
    inline constexpr std::string_view kWebSchedulerKey = "web";

    // test -> Test, webtest -> Web, everything else (build/configure/all) -> Build.
    [[nodiscard]] Orchestrator::BuildJobClass job_class_for_action(std::string_view action);

    // "r:<repo_id>" when the caller has a repo row, else "w:<normalized working_dir>".
    [[nodiscard]] std::string repo_or_worktree_key(const std::optional<std::int64_t>& repo_id, const std::string& working_dir);

    // The bucket from already-derived scope facts: `scoped` = a scope=quick|touched
    // test job, `browser` = a scope=browser webtest job.
    [[nodiscard]] std::string key_for_job(
        const std::optional<std::int64_t>& repo_id, const std::string& working_dir, std::string_view action, bool scoped, bool browser);

    // True for a `webtest` row whose targets_json carries "scope=browser".
    [[nodiscard]] bool is_browser_webtest(std::string_view action, std::string_view targets_json);

    // The bucket of a stored row, derived from its own action/targets_json/
    // attempt_of the way the submit path derived it (a rerun attempt is never scoped).
    [[nodiscard]] std::string key_for_row(const Storage::BuildJobRow& row);
} // namespace kaarne::Mcp::Tools::SchedulerKey
