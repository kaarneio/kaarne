// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/SessionReapInputs.hpp"
#include "kaarne/Storage/BuildJobStore.hpp"

#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <cctype>
#include <fstream>
#include <sstream>
#include <unordered_set>

// See this
// file's own header comment. Read-only against the database throughout.

namespace kaarne::Orchestrator
{
    std::expected<std::vector<SessionAgeRecord>, Error> load_session_age_records(Storage::Database& db)
    {
        auto rows = Storage::list_agent_sessions_for_workspaces(db, std::nullopt, Storage::AgentSessionFilter{.include_quick = true});
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        std::vector<SessionAgeRecord> records;
        records.reserve(rows->size());
        for (auto& row : *rows)
        {
            records.push_back(SessionAgeRecord{
                .session_id = std::move(row.session_id),
                .status = std::move(row.status),
                .working_dir = std::move(row.working_dir),
                .closed_at = std::move(row.closed_at),
                .updated_at = std::move(row.updated_at),
                .os_pid = row.os_pid,
                .resumable = !row.external_session_id.empty(),
            });
        }
        return records;
    }

    std::expected<std::vector<std::pair<std::string, std::string>>, Error> load_active_build_jobs(Storage::Database& db)
    {
        std::vector<std::pair<std::string, std::string>> jobs;
        auto running = Storage::list_running_build_jobs(db);
        if (!running)
        {
            return std::unexpected(running.error());
        }
        for (const auto& row : *running)
        {
            jobs.emplace_back(row.job_id, row.status);
        }
        auto queued = Storage::list_queued_build_jobs(db);
        if (!queued)
        {
            return std::unexpected(queued.error());
        }
        for (const auto& row : *queued)
        {
            jobs.emplace_back(row.job_id, row.status);
        }
        // orphaned-alive has no list of its own: the newest rows, filtered (bounded).
        auto recent = Storage::list_build_jobs(db, std::nullopt, std::nullopt, 5000);
        if (!recent)
        {
            return std::unexpected(recent.error());
        }
        for (const auto& row : *recent)
        {
            if (row.status == "orphaned-alive")
            {
                jobs.emplace_back(row.job_id, row.status);
            }
        }
        return jobs;
    }

    std::vector<std::filesystem::path> load_local_repo_roots(Storage::Database& db)
    {
        std::vector<std::optional<std::int64_t>> workspace_scopes{std::nullopt}; // the unassigned bucket
        if (auto workspaces = Storage::list_workspaces(db); workspaces)
        {
            for (const auto& workspace : *workspaces)
            {
                workspace_scopes.push_back(workspace.workspace_id);
            }
        }

        std::vector<std::filesystem::path> repo_roots;
        std::unordered_set<std::string> seen;
        for (const auto& scope : workspace_scopes)
        {
            auto repos = Storage::list_repos(db, scope);
            if (!repos)
            {
                continue;
            }
            for (const auto& repo : *repos)
            {
                auto local_root = Storage::repo_local_root(db, repo.repo_id);
                if (!local_root || !local_root->has_value() || (*local_root)->empty())
                {
                    continue; // no checkout on this machine -- nothing under a worktree root to sweep
                }
                const std::filesystem::path root = path_from_utf8(**local_root);
                if (seen.insert(census_path_key(root)).second)
                {
                    repo_roots.push_back(root);
                }
            }
        }
        return repo_roots;
    }

    std::string census_path_key(const std::filesystem::path& path)
    {
        std::string text = utf8_string(path.lexically_normal());
        for (char& c : text)
        {
            if (c == '\\')
            {
                c = '/';
            }
        }
        while (text.size() > 1 && text.back() == '/')
        {
            text.pop_back();
        }
        return Platform::path_key(std::move(text));
    }

    std::optional<BuildCensusBytes> read_build_census_bytes()
    {
        std::ifstream in(build_census_path(), std::ios::binary);
        if (!in)
        {
            return std::nullopt;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();
        const nlohmann::json object = nlohmann::json::parse(buffer.str(), nullptr, /*allow_exceptions=*/false);
        if (!object.is_object() || !object.contains("entries") || !object.at("entries").is_array())
        {
            return std::nullopt;
        }
        BuildCensusBytes result;
        if (object.contains("at") && object.at("at").is_string())
        {
            result.at = object.at("at").get<std::string>();
        }
        for (const auto& entry : object.at("entries"))
        {
            if (!entry.is_object() || !entry.contains("path") || !entry.at("path").is_string() || !entry.contains("bytes") ||
                !entry.at("bytes").is_number_unsigned())
            {
                continue;
            }
            result.bytes_by_path[census_path_key(path_from_utf8(entry.at("path").get<std::string>()))] =
                entry.at("bytes").get<std::uint64_t>();
        }
        return result;
    }
} // namespace kaarne::Orchestrator
