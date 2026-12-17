// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/TaskDeliverables.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Mcp/ContentRoutes.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <utility>

namespace kaarne::Mcp
{
    namespace
    {
        namespace fs = std::filesystem;

        // '/' separated, no trailing '/' (except a bare drive root's).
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

        // The comparison form: this platform's path-key rule (Windows folds ASCII case).
        [[nodiscard]] std::string compare_form(std::string text)
        {
            return kaarne::Platform::path_key(std::move(text));
        }

        [[nodiscard]] std::optional<std::int64_t> modified_ns_of(const fs::path& path)
        {
            std::error_code ec;
            const auto written = fs::last_write_time(path, ec);
            if (ec)
            {
                return std::nullopt;
            }
            const auto system = std::chrono::clock_cast<std::chrono::system_clock>(written);
            return std::chrono::duration_cast<std::chrono::nanoseconds>(system.time_since_epoch()).count();
        }

        [[nodiscard]] std::string sha256_of_file(const fs::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return {};
            }
            kaarne::Sha256 digest;
            std::array<char, 64 * 1024> buffer{};
            while (in)
            {
                in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const auto got = in.gcount();
                if (got > 0)
                {
                    digest.update(buffer.data(), static_cast<std::size_t>(got));
                }
            }
            if (in.bad())
            {
                return {};
            }
            return digest.hex_digest();
        }

        [[nodiscard]] std::string modified_at_text(std::int64_t ns)
        {
            const std::chrono::sys_time<std::chrono::seconds> at{std::chrono::floor<std::chrono::seconds>(std::chrono::nanoseconds{ns})};
            return std::format("{:%Y-%m-%dT%H:%M:%S}Z", at);
        }

        // The deepest repo whose local_root holds `canonical` ('/' form): its id and the path below it.
        [[nodiscard]] std::optional<std::pair<std::int64_t, std::string>> repo_of(
            const std::string& canonical, const std::vector<Storage::RepoLocalRoot>& repos)
        {
            const std::string key = compare_form(canonical);
            std::optional<std::pair<std::int64_t, std::string>> best;
            std::size_t best_length = 0;
            for (const auto& repo : repos)
            {
                std::error_code ec;
                const fs::path root = fs::weakly_canonical(kaarne::path_from_utf8(repo.local_root), ec);
                if (ec)
                {
                    continue;
                }
                const std::string root_text = slash_path(root);
                const std::string root_key = compare_form(root_text);
                if (root_key.empty())
                {
                    continue;
                }
                const bool inside = key == root_key ||
                    (key.size() > root_key.size() && key.compare(0, root_key.size(), root_key) == 0 &&
                     (root_key.back() == '/' || key[root_key.size()] == '/'));
                if (!inside || (best && root_key.size() <= best_length))
                {
                    continue;
                }
                std::string relative;
                if (key != root_key)
                {
                    relative = canonical.substr(root_key.size());
                    while (!relative.empty() && relative.front() == '/')
                    {
                        relative.erase(relative.begin());
                    }
                }
                best = std::pair{repo.repo_id, std::move(relative)};
                best_length = root_key.size();
            }
            return best;
        }

        // Absolute, else the reason. `raw` is quoted back as given.
        [[nodiscard]] std::expected<fs::path, std::string> absolute_path(std::string_view raw)
        {
            if (raw.empty())
            {
                return std::unexpected(std::string("a deliverable path is empty: declare it by its absolute path"));
            }
            const fs::path path = kaarne::path_from_utf8(raw);
            if (!path.is_absolute())
            {
                return std::unexpected("`" + std::string(raw) + "` is not an absolute path: declare a deliverable by its absolute path");
            }
            return path;
        }

        [[nodiscard]] std::vector<ContentRoot> every_content_root(const std::vector<Storage::RepoLocalRoot>& repos)
        {
            std::vector<ContentRoot> roots;
            roots.reserve(repos.size() + 2);
            roots.push_back(ContentRoot{.kind = ContentRootKind::Evidence, .path = content_evidence_root(), .repo_id = 0, .stored_root = {}});
            roots.push_back(ContentRoot{.kind = ContentRootKind::BuildLogs, .path = content_build_log_root(), .repo_id = 0, .stored_root = {}});
            for (const auto& repo : repos)
            {
                roots.push_back(ContentRoot{
                    .kind = ContentRootKind::Repo, .path = kaarne::path_from_utf8(repo.local_root), .repo_id = repo.repo_id, .stored_root = repo.local_root});
            }
            return roots;
        }
    } // namespace

    DeliverableMeasure measure_deliverable_path(std::string_view path, bool hash)
    {
        DeliverableMeasure measure;
        const fs::path at = kaarne::path_from_utf8(path);
        std::error_code ec;
        const auto status = fs::status(at, ec);
        if (ec || !fs::exists(status))
        {
            return measure;
        }
        measure.exists = true;
        measure.modified_ns = modified_ns_of(at);
        if (fs::is_directory(status))
        {
            measure.is_folder = true;
            std::int64_t entries = 0;
            for (fs::directory_iterator it(at, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
            {
                ++entries;
            }
            measure.entry_count = entries;
            return measure;
        }
        const auto size = fs::file_size(at, ec);
        if (!ec)
        {
            measure.size_bytes = static_cast<std::int64_t>(size);
            if (hash && size <= kContentBinaryMaxBytes)
            {
                measure.sha256 = sha256_of_file(at);
            }
        }
        return measure;
    }

    std::expected<Storage::TaskDeliverableDeclaration, std::string> examine_deliverable_path(
        std::string_view raw_path, const std::vector<Storage::RepoLocalRoot>& repos)
    {
        auto path = absolute_path(raw_path);
        if (!path)
        {
            return std::unexpected(std::move(path).error());
        }
        std::error_code ec;
        const auto status = fs::status(*path, ec);
        if (ec || !fs::exists(status))
        {
            return std::unexpected("`" + std::string(raw_path) + "` does not exist: a deliverable is declared once it is on disk");
        }
        if (!fs::is_regular_file(status) && !fs::is_directory(status))
        {
            return std::unexpected("`" + std::string(raw_path) + "` is neither a file nor a folder");
        }
        const fs::path canonical = fs::weakly_canonical(*path, ec);
        if (ec)
        {
            return std::unexpected("`" + std::string(raw_path) + "` cannot be resolved: " + ec.message());
        }
        Storage::TaskDeliverableDeclaration item;
        item.path = slash_path(canonical);
        const DeliverableMeasure measure = measure_deliverable_path(item.path, /*hash=*/true);
        if (!measure.exists)
        {
            return std::unexpected("`" + std::string(raw_path) + "` does not exist: a deliverable is declared once it is on disk");
        }
        item.kind = measure.is_folder ? "folder" : "file";
        item.size_bytes = measure.size_bytes;
        item.modified_ns = measure.modified_ns;
        item.entry_count = measure.entry_count;
        item.sha256 = measure.sha256;
        if (!measure.is_folder && measure.size_bytes && static_cast<std::uint64_t>(*measure.size_bytes) <= kContentBinaryMaxBytes &&
            measure.sha256.empty())
        {
            return std::unexpected("`" + std::string(raw_path) + "` cannot be read");
        }
        if (auto repo = repo_of(item.path, repos))
        {
            item.repo_id = repo->first;
            item.repo_path = std::move(repo->second);
        }
        item.path_only = !locate_content_path(item.path, every_content_root(repos)).has_value();
        return item;
    }

    std::expected<Storage::TaskDeliverableKey, std::string> deliverable_removal_key(
        std::string_view raw_path, const std::vector<Storage::RepoLocalRoot>& repos)
    {
        auto path = absolute_path(raw_path);
        if (!path)
        {
            return std::unexpected(std::move(path).error());
        }
        std::error_code ec;
        fs::path canonical = fs::weakly_canonical(*path, ec);
        if (ec)
        {
            canonical = path->lexically_normal();
        }
        Storage::TaskDeliverableKey key;
        key.path = slash_path(canonical);
        if (auto repo = repo_of(key.path, repos))
        {
            key.repo_id = repo->first;
            key.repo_path = std::move(repo->second);
        }
        return key;
    }

    std::string deliverable_current_path(const Storage::TaskDeliverable& row, const std::vector<Storage::RepoLocalRoot>& repos)
    {
        if (row.repo_id)
        {
            for (const auto& repo : repos)
            {
                if (repo.repo_id == *row.repo_id)
                {
                    std::string root = slash_path(kaarne::path_from_utf8(repo.local_root));
                    return row.repo_path.empty() ? root : root + (root.ends_with('/') ? "" : "/") + row.repo_path;
                }
            }
        }
        return row.path;
    }

    std::string deliverable_state(const Storage::TaskDeliverable& row, const std::vector<Storage::RepoLocalRoot>& repos, DeliverableMeasure* current)
    {
        const std::string path = deliverable_current_path(row, repos);
        DeliverableMeasure measure = measure_deliverable_path(path, /*hash=*/false);
        const auto finish = [&](std::string state) {
            if (current != nullptr)
            {
                *current = std::move(measure);
            }
            return state;
        };
        if (!measure.exists)
        {
            return finish("missing");
        }
        if (measure.is_folder != (row.kind == "folder"))
        {
            return finish("changed");
        }
        if (measure.is_folder)
        {
            return finish(measure.entry_count == row.entry_count && measure.modified_ns == row.modified_ns ? "present" : "changed");
        }
        if (measure.size_bytes != row.size_bytes)
        {
            return finish("changed");
        }
        if (measure.modified_ns == row.modified_ns)
        {
            return finish("present");
        }
        // Same size, another time: only the content can tell. Without a stored hash (over the cap) it is "changed".
        if (row.sha256.empty())
        {
            return finish("changed");
        }
        measure = measure_deliverable_path(path, /*hash=*/true);
        return finish(!measure.sha256.empty() && measure.sha256 == row.sha256 ? "present" : "changed");
    }

    std::expected<DeliverableSnapshot, Error> load_deliverable_snapshot(Storage::Database& db, std::string_view task_id, bool for_declaring)
    {
        DeliverableSnapshot snapshot;
        auto rows = Storage::list_task_deliverables(db, task_id);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        snapshot.rows = std::move(*rows);
        if (snapshot.rows.empty() && !for_declaring)
        {
            return snapshot; // a read with nothing to measure needs no repo list; a declaration always does
        }
        auto repos = Storage::list_repo_local_roots(db);
        if (!repos)
        {
            return std::unexpected(repos.error());
        }
        snapshot.repos = std::move(*repos);
        for (const auto& row : snapshot.rows)
        {
            if (!row.repo_id || snapshot.repo_names.contains(*row.repo_id))
            {
                continue;
            }
            auto name = Storage::live_repo_name(db, *row.repo_id);
            if (!name)
            {
                return std::unexpected(name.error());
            }
            if (*name)
            {
                snapshot.repo_names.emplace(*row.repo_id, **name);
            }
        }
        return snapshot;
    }

    std::expected<Storage::TaskDeliverableChange, std::string> plan_deliverable_change(
        const DeliverableSnapshot& snapshot, std::string_view task_id, const std::vector<DeliverableRequestItem>& declare,
        const std::vector<std::string>& remove, std::string actor, std::string source)
    {
        if (declare.empty() && remove.empty())
        {
            return std::unexpected(std::string("nothing was written: no path named"));
        }
        if (declare.size() + remove.size() > kDeliverablesPerCallMax)
        {
            return std::unexpected("nothing was written: " + std::to_string(declare.size() + remove.size()) +
                                   " paths in one call; at most " + std::to_string(kDeliverablesPerCallMax) + " per call");
        }
        Storage::TaskDeliverableChange change;
        change.actor = std::move(actor);
        change.source = std::move(source);
        std::vector<std::string> refusals;
        for (const auto& path : remove)
        {
            auto key = deliverable_removal_key(path, snapshot.repos);
            if (!key)
            {
                refusals.push_back(std::move(key).error());
                continue;
            }
            if (Storage::find_task_deliverable(snapshot.rows, *key) == nullptr)
            {
                refusals.push_back("`" + path + "` is not a deliverable of task " + std::string(task_id));
                continue;
            }
            change.remove.push_back(std::move(*key));
        }
        std::size_t added = 0;
        for (const auto& item : declare)
        {
            auto examined = examine_deliverable_path(item.path, snapshot.repos);
            if (!examined)
            {
                refusals.push_back(std::move(examined).error());
                continue;
            }
            examined->title = item.title;
            const Storage::TaskDeliverableKey key{.path = examined->path, .repo_id = examined->repo_id, .repo_path = examined->repo_path};
            if (Storage::find_task_deliverable(snapshot.rows, key) == nullptr)
            {
                ++added;
            }
            change.declare.push_back(std::move(*examined));
        }
        const std::size_t before_removals = snapshot.rows.size() + added;
        const std::size_t listed_after = before_removals > change.remove.size() ? before_removals - change.remove.size() : 0;
        if (refusals.empty() && listed_after > kDeliverablesPerTaskMax)
        {
            refusals.push_back("task " + std::string(task_id) + " would list " + std::to_string(listed_after) + " deliverables; at most " +
                               std::to_string(kDeliverablesPerTaskMax) + " per task");
        }
        if (!refusals.empty())
        {
            std::string message = "nothing was written: ";
            for (std::size_t i = 0; i < refusals.size(); ++i)
            {
                message += (i > 0 ? "; " : "") + refusals[i];
            }
            return std::unexpected(std::move(message));
        }
        return change;
    }

    nlohmann::json deliverables_json(const DeliverableSnapshot& snapshot)
    {
        const auto measures_json = [](std::optional<std::int64_t> bytes, std::string_view sha256, std::optional<std::int64_t> entries,
                                      std::optional<std::int64_t> modified_ns) {
            nlohmann::json out = nlohmann::json::object();
            if (bytes)
            {
                out["bytes"] = *bytes;
            }
            if (!sha256.empty())
            {
                out["sha256"] = std::string(sha256);
            }
            if (entries)
            {
                out["entries"] = *entries;
            }
            if (modified_ns)
            {
                out["modifiedAt"] = modified_at_text(*modified_ns);
            }
            return out;
        };
        nlohmann::json out = nlohmann::json::array();
        for (const auto& row : snapshot.rows)
        {
            DeliverableMeasure current;
            const std::string state = deliverable_state(row, snapshot.repos, &current);
            nlohmann::json item{
                {"path", deliverable_current_path(row, snapshot.repos)},
                {"kind", row.kind},
                {"ordinal", row.ordinal},
                {"state", state},
                {"declared", measures_json(row.size_bytes, row.sha256, row.entry_count, row.modified_ns)},
                {"pathOnly", row.path_only},
                {"declaredBy", row.declared_by},
                {"declaredAt", row.declared_at},
                {"source", row.source},
            };
            if (row.title)
            {
                item["title"] = *row.title;
            }
            if (row.repo_id)
            {
                item["repoId"] = *row.repo_id;
                item["repoPath"] = row.repo_path;
                if (auto name = snapshot.repo_names.find(*row.repo_id); name != snapshot.repo_names.end())
                {
                    item["repo"] = name->second;
                }
            }
            if (current.exists)
            {
                item["current"] = measures_json(current.size_bytes, current.sha256, current.entry_count, current.modified_ns);
            }
            if (row.path_only)
            {
                item["pathOnlyNote"] = std::string(kDeliverablePathOnlyNote);
            }
            out.push_back(std::move(item));
        }
        return out;
    }
} // namespace kaarne::Mcp
