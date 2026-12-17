// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/DeliverableCandidates.hpp"

#include "kaarne/Mcp/ContentRoutes.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <map>
#include <set>

namespace kaarne::Mcp
{
    namespace
    {
        namespace fs = std::filesystem;

        [[nodiscard]] std::string slash_path(const fs::path& path)
        {
            std::string text = kaarne::utf8_string(path);
            std::replace(text.begin(), text.end(), '\\', '/');
            while (text.size() > 1 && text.back() == '/' && !(text.size() == 3 && text[1] == ':'))
            {
                text.pop_back();
            }
            return text;
        }

        [[nodiscard]] std::string key_of(const std::string& slashed)
        {
            return kaarne::Platform::path_key(slashed);
        }

        // `key` is `root` or lies below it ('/' form, comparison keys).
        [[nodiscard]] bool is_under(const std::string& key, const std::string& root)
        {
            if (root.empty())
            {
                return false;
            }
            return key == root ||
                (key.size() > root.size() && key.compare(0, root.size(), root) == 0 && (root.back() == '/' || key[root.size()] == '/'));
        }

        [[nodiscard]] std::string canonical_slashed(const fs::path& path)
        {
            std::error_code ec;
            const fs::path canonical = fs::weakly_canonical(path, ec);
            return slash_path(ec ? path.lexically_normal() : canonical);
        }

        [[nodiscard]] std::string modified_at_text(std::int64_t ns)
        {
            const std::chrono::sys_time<std::chrono::seconds> at{std::chrono::floor<std::chrono::seconds>(std::chrono::nanoseconds{ns})};
            return std::format("{:%Y-%m-%dT%H:%M:%S}Z", at);
        }

        // Is the file below `worktree_key` but inside a nested git checkout (a .git entry on the way up, below the
        // worktree root)? Then its git top level is not the session's own.
        [[nodiscard]] bool in_nested_repo(const fs::path& file, const std::string& worktree_key)
        {
            std::error_code ec;
            for (fs::path dir = file.parent_path(); !dir.empty(); dir = dir.parent_path())
            {
                const std::string dir_key = key_of(slash_path(dir));
                if (!is_under(dir_key, worktree_key) || dir_key == worktree_key)
                {
                    return false;
                }
                if (fs::exists(dir / ".git", ec))
                {
                    return true;
                }
                if (dir == dir.parent_path())
                {
                    return false;
                }
            }
            return false;
        }
    } // namespace

    std::expected<CandidateInput, Error> load_candidate_input(Storage::Database& db, std::string_view task_id)
    {
        CandidateInput input;
        input.task_id = std::string(task_id);
        auto declared = load_deliverable_snapshot(db, task_id, /*for_declaring=*/true);
        if (!declared)
        {
            return std::unexpected(declared.error());
        }
        input.declared = std::move(*declared);

        auto links = Storage::list_links(db, "task", task_id);
        if (!links)
        {
            return std::unexpected(links.error());
        }
        std::set<std::string> seen;
        for (const auto& link : *links)
        {
            if (link.target_kind != "session" || (link.relation != "spawned" && link.relation != "worked_in") ||
                input.sessions.size() >= kCandidateSessionsMax || !seen.insert(link.target_id).second)
            {
                continue;
            }
            auto row = Storage::get_agent_session(db, link.target_id);
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!row->has_value())
            {
                continue;
            }
            auto written = Storage::list_agent_session_written_paths(db, link.target_id);
            if (!written)
            {
                return std::unexpected(written.error());
            }
            input.sessions.push_back(CandidateSession{
                .session_id = link.target_id, .working_dir = (*row)->working_dir, .written = std::move(*written)});
        }
        return input;
    }

    DeliverableCandidates find_deliverable_candidates(const CandidateInput& input, std::size_t limit)
    {
        // What is declared: a listed row's path (where it is read now) and its declared path; a folder covers what is in it.
        std::vector<std::string> declared_keys;
        for (const auto& row : input.declared.rows)
        {
            declared_keys.push_back(key_of(deliverable_current_path(row, input.declared.repos)));
            declared_keys.push_back(key_of(row.path));
        }
        const auto is_declared = [&](const std::string& key) {
            return std::any_of(declared_keys.begin(), declared_keys.end(), [&](const std::string& declared) { return is_under(key, declared); });
        };

        std::error_code ec;
        const fs::path evidence = content_evidence_root() / input.task_id;
        const bool has_evidence = !input.task_id.empty() && fs::is_directory(evidence, ec);
        const std::string evidence_path = has_evidence ? canonical_slashed(evidence) : std::string();
        const std::string evidence_key = key_of(evidence_path);

        std::map<std::string, DeliverableCandidate> found; // by comparison key
        if (has_evidence && !is_declared(evidence_key))
        {
            DeliverableCandidate candidate;
            candidate.path = evidence_path;
            candidate.kind = "folder";
            candidate.reason = "evidence";
            const DeliverableMeasure measure = measure_deliverable_path(evidence_path, /*hash=*/false);
            candidate.entry_count = measure.entry_count;
            candidate.modified_ns = measure.modified_ns;
            found.emplace(evidence_key, std::move(candidate));
        }

        for (const auto& session : input.sessions)
        {
            const std::string worktree_key = session.working_dir.empty() ? std::string() : key_of(canonical_slashed(kaarne::path_from_utf8(session.working_dir)));
            for (const auto& raw : session.written)
            {
                const fs::path raw_path = kaarne::path_from_utf8(raw);
                if (!raw_path.is_absolute())
                {
                    continue; // cannot be placed without the call's own cwd
                }
                const std::string path = canonical_slashed(raw_path);
                const std::string key = key_of(path);
                if (is_declared(key) || (has_evidence && is_under(key, evidence_key)))
                {
                    continue;
                }
                std::string reason;
                if (worktree_key.empty() || !is_under(key, worktree_key))
                {
                    reason = "outside_worktree";
                }
                else if (in_nested_repo(fs::path(path), worktree_key))
                {
                    reason = "other_repo";
                }
                else
                {
                    continue; // the session's own worktree, its own repo: the commit carries it
                }
                if (auto hit = found.find(key); hit != found.end())
                {
                    auto& ids = hit->second.sessions;
                    if (std::find(ids.begin(), ids.end(), session.session_id) == ids.end())
                    {
                        ids.push_back(session.session_id);
                    }
                    continue;
                }
                const DeliverableMeasure measure = measure_deliverable_path(path, /*hash=*/false);
                if (!measure.exists || measure.is_folder)
                {
                    continue; // gone (a temp file) or no longer a file
                }
                DeliverableCandidate candidate;
                candidate.path = path;
                candidate.kind = "file";
                candidate.reason = std::move(reason);
                candidate.sessions.push_back(session.session_id);
                candidate.size_bytes = measure.size_bytes;
                candidate.modified_ns = measure.modified_ns;
                found.emplace(key, std::move(candidate));
            }
        }

        DeliverableCandidates out;
        out.total = found.size();
        // The evidence folder first, then by path.
        std::vector<DeliverableCandidate> ordered;
        ordered.reserve(found.size());
        for (auto& [key, candidate] : found)
        {
            (void)key;
            ordered.push_back(std::move(candidate));
        }
        std::stable_sort(ordered.begin(), ordered.end(), [](const DeliverableCandidate& a, const DeliverableCandidate& b) {
            return (a.reason == "evidence") > (b.reason == "evidence");
        });
        if (ordered.size() > limit)
        {
            ordered.resize(limit);
        }
        out.items = std::move(ordered);
        return out;
    }

    nlohmann::json deliverable_candidates_json(std::string_view task_id, const DeliverableCandidates& candidates)
    {
        nlohmann::json items = nlohmann::json::array();
        for (const auto& candidate : candidates.items)
        {
            nlohmann::json item{
                {"path", candidate.path},
                {"kind", candidate.kind},
                {"reason", candidate.reason},
                {"sessions", candidate.sessions},
            };
            if (candidate.size_bytes)
            {
                item["bytes"] = *candidate.size_bytes;
            }
            if (candidate.entry_count)
            {
                item["entries"] = *candidate.entry_count;
            }
            if (candidate.modified_ns)
            {
                item["modifiedAt"] = modified_at_text(*candidate.modified_ns);
            }
            items.push_back(std::move(item));
        }
        return nlohmann::json{{"taskId", std::string(task_id)}, {"candidates", std::move(items)}, {"total", candidates.total}};
    }

    std::string deliverable_candidates_warning(const DeliverableCandidates& candidates)
    {
        if (candidates.items.empty())
        {
            return {};
        }
        std::string names;
        const std::size_t shown = std::min(candidates.items.size(), kCandidateWarningNames);
        for (std::size_t i = 0; i < shown; ++i)
        {
            names += (i == 0 ? "" : ", ") + candidates.items[i].path;
        }
        const std::size_t more = candidates.total - shown;
        return "DELIVERABLES: " + std::to_string(candidates.total) + " path(s) this task's sessions wrote outside their own worktree (or the evidence folder) are not declared as deliverables: " +
            names + (more > 0 ? " (+" + std::to_string(more) + " more)" : std::string()) +
            " -- declare what is handed over with work(action=\"update\", id=<task>, deliverables=[{path}]) (a warning, never a refusal)";
    }

    std::expected<std::string, Error> origin_task_of_session(Storage::Database& db, std::string_view session_id)
    {
        auto backlinks = Storage::list_backlinks(db, "session", session_id);
        if (!backlinks)
        {
            return std::unexpected(backlinks.error());
        }
        for (const auto& link : *backlinks)
        {
            if (link.relation == "spawned" && link.owner_kind == "task")
            {
                return link.owner_id;
            }
        }
        return std::string();
    }
} // namespace kaarne::Mcp
