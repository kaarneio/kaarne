// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsBuildSchedulerKey.hpp"

#include "kaarne/Mcp/Tools/ToolsBuildTestScope.hpp"
#include "kaarne/Storage/BuildJobStore.hpp"
#include "kaarne/Storage/PathNormalize.hpp"

#include <nlohmann/json.hpp>

// See the header.

namespace kaarne::Mcp::Tools::SchedulerKey
{
    Orchestrator::BuildJobClass job_class_for_action(std::string_view action)
    {
        // `webtest` is its own class -- it never queues behind
        // (nor holds up) a `test` or a build/configure/all job.
        if (action == "test")
        {
            return Orchestrator::BuildJobClass::Test;
        }
        return action == "webtest" ? Orchestrator::BuildJobClass::Web : Orchestrator::BuildJobClass::Build;
    }

    std::string repo_or_worktree_key(const std::optional<std::int64_t>& repo_id, const std::string& working_dir)
    {
        if (repo_id.has_value())
        {
            return "r:" + std::to_string(*repo_id);
        }
        return "w:" + Storage::normalize_path(working_dir);
    }

    std::string key_for_job(
        const std::optional<std::int64_t>& repo_id, const std::string& working_dir, std::string_view action, bool scoped, bool browser)
    {
        if (scoped)
        {
            return "w:" + Storage::normalize_path(working_dir) + "|scoped";
        }
        std::string key = action == "webtest" ? std::string(kWebSchedulerKey) : repo_or_worktree_key(repo_id, working_dir);
        if (browser)
        {
            key += "|browser";
        }
        return key;
    }

    bool is_browser_webtest(std::string_view action, std::string_view targets_json)
    {
        if (action != "webtest" || targets_json.empty())
        {
            return false;
        }
        const auto parsed = nlohmann::json::parse(targets_json, /*cb=*/nullptr, /*allow_exceptions=*/false);
        if (!parsed.is_array())
        {
            return false;
        }
        for (const auto& target : parsed)
        {
            if (target.is_string() && target.get<std::string>() == kWebScopeBrowserTarget)
            {
                return true;
            }
        }
        return false;
    }

    std::string key_for_row(const Storage::BuildJobRow& row)
    {
        const bool scoped =
            row.attempt_of.empty() && TestScope::kind_from_targets_json(row.action, row.targets_json) != TestScope::Kind::Full;
        return key_for_job(row.repo_id, row.working_dir, row.action, scoped, is_browser_webtest(row.action, row.targets_json));
    }
} // namespace kaarne::Mcp::Tools::SchedulerKey
