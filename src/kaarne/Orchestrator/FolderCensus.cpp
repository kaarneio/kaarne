// SPDX-License-Identifier: AGPL-3.0-or-later
// See FolderCensus.hpp.
#include "kaarne/Orchestrator/FolderCensus.hpp"

#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/TreeWalk.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <fstream>
#include <set>
#include <sstream>
#include <system_error>
#include <unordered_set>

namespace kaarne::Orchestrator
{
    namespace
    {
        constexpr std::string_view kRootBuild = "build";
        constexpr std::string_view kRootWorktrees = "worktrees";
        constexpr std::string_view kRootBackups = "backups";

        // Build-root containers whose children are the entries (one level). scratch/ and extra-build/ are
        // where build(action="reserve") makes `<owner slug>-<label>` folders, each with its own manifest.
        constexpr std::array<std::string_view, 5> kOneLevelContainers{"t", "tmp", "scratch", "extra-build", "evidence"};
        // jobs/<repo>/<worktree leaf>: two levels.
        constexpr std::string_view kJobsContainer = "jobs";

        // The current walk's stop poll (one census runs on one thread).
        thread_local const std::function<bool()>* t_should_stop = nullptr; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
        thread_local bool t_stopped = false;                                 // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

        [[nodiscard]] bool stop_now()
        {
            if (!t_stopped && t_should_stop != nullptr && *t_should_stop && (*t_should_stop)())
            {
                t_stopped = true;
            }
            return t_stopped;
        }

        struct WalkTotals
        {
            std::uint64_t bytes = 0;
            std::uint64_t files = 0;
            std::uint64_t errors = 0;
            std::int64_t newest = 0; // Unix seconds
        };

        [[nodiscard]] std::string fold(std::string text)
        {
            return Platform::path_key(std::move(text));
        }

        // The walk itself is Platform::TreeWalk's (the native listing on Windows,
        // std::filesystem elsewhere); a reparse point is never entered.
        void walk_directory(const std::filesystem::path& dir, WalkTotals& totals)
        {
            const Platform::TreeUsage usage = Platform::walk_tree_usage(dir, [] { return stop_now(); });
            totals.bytes += usage.bytes;
            totals.files += usage.files;
            totals.errors += usage.errors;
            totals.newest = std::max(totals.newest, usage.newest);
            if (usage.stopped)
            {
                t_stopped = true;
            }
        }

        struct NodeStat
        {
            bool exists = false;
            bool directory = false;
            bool reparse = false;
            std::uint64_t size = 0;
            std::int64_t mtime = 0;
        };

        [[nodiscard]] NodeStat stat_node(const std::filesystem::path& path)
        {
            const Platform::NodeInfo info = Platform::stat_node_no_follow(path);
            return NodeStat{.exists = info.exists, .directory = info.directory, .reparse = info.link, .size = info.size, .mtime = info.mtime};
        }

        struct Child
        {
            std::filesystem::path path;
            std::string name;
        };

        // The immediate children of `dir`, sorted by name. `errors` counts
        // a listing that failed part-way.
        [[nodiscard]] std::vector<Child> list_children(const std::filesystem::path& dir, std::uint64_t& errors)
        {
            std::vector<Child> children;
            std::error_code ec;
            std::filesystem::directory_iterator it(dir, ec);
            if (ec)
            {
                ++errors;
                return children;
            }
            for (const std::filesystem::directory_iterator end; it != end;)
            {
                children.push_back(Child{it->path(), utf8_string(it->path().filename())});
                std::error_code inc_ec;
                it.increment(inc_ec);
                if (inc_ec)
                {
                    ++errors;
                    break;
                }
            }
            std::sort(children.begin(), children.end(), [](const Child& a, const Child& b) { return a.name < b.name; });
            return children;
        }

        // One entry for `path`: a loose file, a link, or a folder walked whole.
        [[nodiscard]] FolderCensusEntry census_entry(
            std::string_view root, const std::string& area, const Child& child, bool read_manifest, bool backups_root)
        {
            FolderCensusEntry entry;
            entry.root = std::string(root);
            entry.area = area;
            entry.name = child.name;
            entry.path = child.path;
            const NodeStat stat = stat_node(child.path);
            if (!stat.exists)
            {
                // Vanished between the listing and now (a folder someone is
                // deleting by hand): listed with 0 bytes and one walk error.
                entry.walk_errors = 1;
                entry.kind = backups_root ? "db-backup" : "file";
                return entry;
            }
            entry.directory = stat.directory;
            entry.newest_mtime = stat.mtime;
            if (stat.reparse)
            {
                entry.link = true;
                entry.kind = "link"; // never followed, never sized
                return entry;
            }
            if (!stat.directory)
            {
                entry.bytes = stat.size;
                entry.files = 1;
                entry.kind = backups_root ? "db-backup" : "file";
                return entry;
            }

            WalkTotals totals;
            walk_directory(child.path, totals);
            entry.bytes = totals.bytes;
            entry.files = totals.files;
            entry.walk_errors = totals.errors;
            if (totals.files > 0)
            {
                entry.newest_mtime = totals.newest;
            }

            if (backups_root)
            {
                entry.kind = "db-backup";
                return entry;
            }
            if (read_manifest)
            {
                // The ONLY manifest read in this module: the tolerant reader.
                DirManifestRead read = read_dir_manifest(child.path);
                entry.manifest_status = read.status;
                entry.unmanifested_reason = read.reason;
                entry.reason_detail = std::move(read.detail);
                if (read.manifested() && read.manifest)
                {
                    entry.kind = std::string(dir_kind_name(read.manifest->kind));
                    entry.manifest = std::move(read.manifest);
                    entry.unmanifested_reason = UnmanifestedReason::None;
                }
                else
                {
                    entry.kind = "unmanifested";
                }
            }
            return entry;
        }

        [[nodiscard]] bool is_dir_no_reparse(const std::filesystem::path& path)
        {
            const NodeStat stat = stat_node(path);
            return stat.exists && stat.directory && !stat.reparse;
        }

        [[nodiscard]] bool exists_no_throw(const std::filesystem::path& path)
        {
            std::error_code ec;
            return std::filesystem::exists(path, ec) && !ec;
        }

        [[nodiscard]] bool has_own_manifest(const std::filesystem::path& dir)
        {
            return read_dir_manifest(dir).manifested();
        }

        void add(FolderCensusBucket& bucket, const FolderCensusEntry& entry)
        {
            ++bucket.entries;
            bucket.bytes += entry.bytes;
            bucket.files += entry.files;
        }

        // The worktrees root: every top-level dir is a repo slot whose
        // children are the checkouts. Returns slot (folded) -> folded leaf
        // names of the checkout folders in it.
        std::map<std::string, std::set<std::string>> census_worktrees_root(
            const std::filesystem::path& root, FolderCensus& census, FolderCensusRootTotal& total)
        {
            std::map<std::string, std::set<std::string>> slots;
            for (const Child& top : list_children(root, total.walk_errors))
            {
                if (!is_dir_no_reparse(top.path) || exists_no_throw(top.path / ".git"))
                {
                    FolderCensusEntry entry = census_entry(kRootWorktrees, "", top, /*read_manifest=*/true, false);
                    if (entry.directory && !entry.link && exists_no_throw(top.path / ".git"))
                    {
                        entry.kind = "worktree";
                    }
                    census.entries.push_back(std::move(entry));
                    continue;
                }
                auto& names = slots[fold(top.name)];
                const std::vector<Child> children = list_children(top.path, total.walk_errors);
                if (children.empty())
                {
                    // An empty slot is still a top-level child: listed, 0 bytes.
                    census.entries.push_back(census_entry(kRootWorktrees, "", top, /*read_manifest=*/true, false));
                    continue;
                }
                for (const Child& child : children)
                {
                    FolderCensusEntry entry = census_entry(kRootWorktrees, top.name, child, /*read_manifest=*/true, false);
                    if (entry.directory && !entry.link)
                    {
                        names.insert(fold(child.name));
                        if (exists_no_throw(child.path / ".git"))
                        {
                            entry.kind = "worktree"; // a checkout: what its `.git` says, not a manifest
                        }
                    }
                    census.entries.push_back(std::move(entry));
                }
            }
            return slots;
        }

        void pair_with_worktrees(FolderCensusEntry& entry, const std::string& slot, const std::set<std::string>& worktree_names)
        {
            const std::string name = fold(entry.name);
            const std::string primary = fold(slot) + "-main";
            if (worktree_names.contains(name) || name == primary)
            {
                entry.worktree = "paired";
                return;
            }
            // The longest existing worktree leaf (or the primary's) that the
            // name extends with "-<suffix>".
            std::string best;
            const auto consider = [&](const std::string& candidate) {
                if (name.size() > candidate.size() + 1 && name.compare(0, candidate.size(), candidate) == 0 && name[candidate.size()] == '-' &&
                    candidate.size() > best.size())
                {
                    best = candidate;
                }
            };
            for (const auto& worktree : worktree_names)
            {
                consider(worktree);
            }
            consider(primary);
            if (!best.empty())
            {
                entry.worktree = "sibling";
                entry.sibling_of = entry.name.substr(0, best.size());
                return;
            }
            entry.worktree = "orphan";
        }

        void census_build_root(const std::filesystem::path& root, const std::map<std::string, std::set<std::string>>& worktree_slots,
            FolderCensus& census, FolderCensusRootTotal& total)
        {
            static const std::set<std::string> kNoWorktrees;
            for (const Child& top : list_children(root, total.walk_errors))
            {
                const std::string folded = fold(top.name);
                const bool expandable = !top.name.empty() && top.name.front() != '.' && is_dir_no_reparse(top.path) &&
                    !top.name.starts_with("cargo-target-") && !has_own_manifest(top.path);
                const bool one_level =
                    std::find(kOneLevelContainers.begin(), kOneLevelContainers.end(), folded) != kOneLevelContainers.end();
                const bool jobs = folded == kJobsContainer;
                const bool repo_slot = !one_level && !jobs &&
                    (worktree_slots.contains(folded) || exists_no_throw(top.path / path_from_utf8(top.name + "-main")));
                if (!expandable || (!one_level && !jobs && !repo_slot))
                {
                    census.entries.push_back(census_entry(kRootBuild, "", top, /*read_manifest=*/true, false));
                    continue;
                }
                const auto slot_names = worktree_slots.find(folded);
                const std::set<std::string>& names = slot_names == worktree_slots.end() ? kNoWorktrees : slot_names->second;
                const std::vector<Child> children = list_children(top.path, total.walk_errors);
                if (children.empty())
                {
                    census.entries.push_back(census_entry(kRootBuild, "", top, /*read_manifest=*/true, false));
                    continue;
                }
                for (const Child& child : children)
                {
                    if (jobs && is_dir_no_reparse(child.path) && !has_own_manifest(child.path))
                    {
                        const std::string area = top.name + "/" + child.name;
                        const std::vector<Child> leaves = list_children(child.path, total.walk_errors);
                        if (leaves.empty())
                        {
                            census.entries.push_back(census_entry(kRootBuild, top.name, child, /*read_manifest=*/true, false));
                        }
                        for (const Child& leaf : leaves)
                        {
                            census.entries.push_back(census_entry(kRootBuild, area, leaf, /*read_manifest=*/true, false));
                        }
                        continue;
                    }
                    FolderCensusEntry entry = census_entry(kRootBuild, top.name, child, /*read_manifest=*/true, false);
                    if (repo_slot && entry.directory && !entry.link)
                    {
                        pair_with_worktrees(entry, top.name, names);
                    }
                    census.entries.push_back(std::move(entry));
                }
            }
        }

        void census_backups_dir(const std::filesystem::path& root, FolderCensus& census, FolderCensusRootTotal& total)
        {
            for (const Child& child : list_children(root, total.walk_errors))
            {
                census.entries.push_back(census_entry(kRootBackups, "", child, /*read_manifest=*/false, /*backups_root=*/true));
            }
        }

        // `<checkout>/.git` FILE -> the admin dir it names ("gitdir: <path>"),
        // made absolute against the checkout; empty when it is not one.
        [[nodiscard]] std::filesystem::path linked_admin_dir_of(const std::filesystem::path& checkout)
        {
            std::ifstream in(checkout / ".git", std::ios::binary);
            std::string line;
            if (!in || !std::getline(in, line) || !line.starts_with("gitdir:"))
            {
                return {};
            }
            const std::size_t first = line.find_first_not_of(' ', 7);
            const std::size_t last = line.find_last_not_of(" \r\n");
            if (first == std::string::npos || last == std::string::npos || last < first)
            {
                return {};
            }
            std::filesystem::path admin = path_from_utf8(line.substr(first, last - first + 1));
            if (admin.is_relative())
            {
                admin = checkout / admin;
            }
            return admin.lexically_normal();
        }

        [[nodiscard]] std::string iso_utc(std::chrono::system_clock::time_point time)
        {
            return format_system_time_utc(time);
        }

        [[nodiscard]] nlohmann::json bucket_json(const FolderCensusBucket& bucket)
        {
            return nlohmann::json{{"entries", bucket.entries}, {"bytes", bucket.bytes}, {"files", bucket.files}};
        }

        [[nodiscard]] std::optional<FolderCensusBucket> bucket_from_json(const nlohmann::json& value)
        {
            if (!value.is_object())
            {
                return std::nullopt;
            }
            FolderCensusBucket bucket;
            bucket.entries = value.value("entries", std::uint64_t{0});
            bucket.bytes = value.value("bytes", std::uint64_t{0});
            bucket.files = value.value("files", std::uint64_t{0});
            return bucket;
        }

        [[nodiscard]] nlohmann::json null_if_empty(const std::string& text)
        {
            return text.empty() ? nlohmann::json(nullptr) : nlohmann::json(text);
        }

        [[nodiscard]] std::string string_or_empty(const nlohmann::json& object, const char* key)
        {
            const auto it = object.find(key);
            return it != object.end() && it->is_string() ? it->get<std::string>() : std::string();
        }

        [[nodiscard]] std::optional<UnmanifestedReason> parse_reason(std::string_view name)
        {
            for (const auto reason : {UnmanifestedReason::None, UnmanifestedReason::Missing, UnmanifestedReason::Unreadable,
                     UnmanifestedReason::Corrupt, UnmanifestedReason::WrongSchema, UnmanifestedReason::Invalid})
            {
                if (unmanifested_reason_name(reason) == name)
                {
                    return reason;
                }
            }
            return std::nullopt;
        }
    } // namespace

    FolderCensusEntry census_folder_entry(std::string_view root, const std::string& area, const std::filesystem::path& path)
    {
        return census_entry(root, area, Child{path, utf8_string(path.filename())}, /*read_manifest=*/true, /*backups_root=*/root == kRootBackups);
    }

    FolderCensusRoots resolve_folder_census_roots(const std::string& database_path)
    {
        FolderCensusRoots roots;
        roots.build_root = build_root();
        roots.worktrees_root = central_worktrees_root();
        const BackupSettingsResolution backups = database_path.empty() ? resolve_backup_settings() : resolve_backup_settings(database_path);
        if (!backups.dir.empty())
        {
            roots.backups_dir = path_from_utf8(backups.dir);
        }
        return roots;
    }

    FolderCensus run_folder_census(
        const FolderCensusRoots& roots, std::chrono::system_clock::time_point now, const std::function<bool()>& should_stop)
    {
        const auto started = std::chrono::steady_clock::now();
        FolderCensus census;
        census.at = now;
        t_should_stop = &should_stop;
        t_stopped = false;
        struct ResetStop
        {
            ~ResetStop()
            {
                t_should_stop = nullptr;
                t_stopped = false;
            }
        } reset_stop;

        const auto open_root = [&census](std::string_view name, const std::filesystem::path& path) -> FolderCensusRootTotal& {
            FolderCensusRootTotal total;
            total.root = std::string(name);
            total.path = path;
            total.present = !path.empty() && is_dir_no_reparse(path);
            census.roots.push_back(std::move(total));
            return census.roots.back();
        };

        // The worktrees root first: the build root's pairing reads its slots.
        std::map<std::string, std::set<std::string>> worktree_slots;
        {
            FolderCensusRootTotal& total = open_root(kRootWorktrees, roots.worktrees_root);
            if (total.present)
            {
                worktree_slots = census_worktrees_root(roots.worktrees_root, census, total);
            }
        }
        {
            FolderCensusRootTotal& total = open_root(kRootBuild, roots.build_root);
            if (total.present)
            {
                census_build_root(roots.build_root, worktree_slots, census, total);
            }
        }
        {
            FolderCensusRootTotal& total = open_root(kRootBackups, roots.backups_dir);
            // A backups dir under the build root (or the worktrees root) is
            // already counted there -- never twice.
            const auto under = [](const std::filesystem::path& outer, const std::filesystem::path& inner) {
                if (outer.empty() || inner.empty())
                {
                    return false;
                }
                const std::string outer_key = folder_census_path_key(outer);
                const std::string inner_key = folder_census_path_key(inner);
                return inner_key == outer_key || (inner_key.size() > outer_key.size() && inner_key.compare(0, outer_key.size(), outer_key) == 0 &&
                                                     inner_key[outer_key.size()] == '/');
            };
            if (total.present && !under(roots.build_root, roots.backups_dir) && !under(roots.worktrees_root, roots.backups_dir))
            {
                census_backups_dir(roots.backups_dir, census, total);
            }
        }

        // Order: root (worktrees, build, backups as walked), area, then
        // manifested before unmanifested (unmanifested last), name.
        const auto root_rank = [](const std::string& root) { return root == kRootWorktrees ? 0 : root == kRootBuild ? 1 : 2; };
        std::stable_sort(census.entries.begin(), census.entries.end(), [&root_rank](const FolderCensusEntry& a, const FolderCensusEntry& b) {
            if (a.root != b.root)
            {
                return root_rank(a.root) < root_rank(b.root);
            }
            if (a.area != b.area)
            {
                return a.area < b.area;
            }
            const bool a_unmanifested = a.kind == "unmanifested";
            const bool b_unmanifested = b.kind == "unmanifested";
            if (a_unmanifested != b_unmanifested)
            {
                return b_unmanifested;
            }
            return a.name < b.name;
        });

        for (const auto& entry : census.entries)
        {
            for (auto& root : census.roots)
            {
                if (root.root == entry.root)
                {
                    add(root.total, entry);
                    root.walk_errors += entry.walk_errors;
                }
            }
            add(census.total, entry);
            add(census.by_kind[entry.kind], entry);
            add(census.by_area[entry.root + ":" + entry.area], entry);
            if (entry.root == kRootBuild && entry.directory && !entry.link)
            {
                add(census.by_manifest[std::string(dir_manifest_status_name(entry.manifest_status))], entry);
            }
        }
        census.stopped = t_stopped;
        census.duration = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
        return census;
    }

    nlohmann::json folder_census_to_json(const FolderCensus& census)
    {
        nlohmann::json roots = nlohmann::json::array();
        for (const auto& root : census.roots)
        {
            nlohmann::json row = bucket_json(root.total);
            row["root"] = root.root;
            row["path"] = utf8_string(root.path);
            row["present"] = root.present;
            row["walkErrors"] = root.walk_errors;
            roots.push_back(std::move(row));
        }
        const auto buckets = [](const std::map<std::string, FolderCensusBucket>& map) {
            nlohmann::json out = nlohmann::json::object();
            for (const auto& [key, bucket] : map)
            {
                out[key] = bucket_json(bucket);
            }
            return out;
        };
        nlohmann::json entries = nlohmann::json::array();
        for (const auto& entry : census.entries)
        {
            nlohmann::json row{
                {"root", entry.root},
                {"area", entry.area},
                {"name", entry.name},
                {"path", utf8_string(entry.path)},
                {"dir", entry.directory},
                {"bytes", entry.bytes},
                {"files", entry.files},
                {"newestMtime", entry.newest_mtime},
                {"kind", entry.kind},
            };
            if (entry.link)
            {
                row["link"] = true;
            }
            if (entry.walk_errors > 0)
            {
                row["walkErrors"] = entry.walk_errors;
            }
            if (entry.directory && !entry.link && entry.root != kRootBackups)
            {
                row["manifest"] = std::string(dir_manifest_status_name(entry.manifest_status));
                if (entry.manifest_status == DirManifestStatus::Unmanifested)
                {
                    row["reason"] = std::string(unmanifested_reason_name(entry.unmanifested_reason));
                    row["reasonDetail"] = entry.reason_detail;
                }
            }
            if (entry.manifest)
            {
                const DirManifest& manifest = *entry.manifest;
                row["owner"] = nlohmann::json{
                    {"sessionId", null_if_empty(manifest.owner_session_id)},
                    {"workingDir", null_if_empty(manifest.owner_working_dir)},
                    {"workspace", null_if_empty(manifest.workspace)},
                    {"repo", null_if_empty(manifest.repo)},
                    {"taskId", null_if_empty(manifest.task_id)},
                };
                row["keepUntil"] = null_if_empty(manifest.keep_until);
                row["createdAt"] = null_if_empty(manifest.created_at);
                row["madeBy"] = std::string(dir_made_by_name(manifest.made_by));
                row["label"] = null_if_empty(manifest.label);
            }
            if (!entry.worktree.empty())
            {
                row["worktree"] = entry.worktree;
                if (!entry.sibling_of.empty())
                {
                    row["siblingOf"] = entry.sibling_of;
                }
            }
            entries.push_back(std::move(row));
        }
        return nlohmann::json{
            {"schema", census.schema},
            {"at", census.at ? nlohmann::json(iso_utc(*census.at)) : nlohmann::json(nullptr)},
            {"durationMs", census.duration.count()},
            {"roots", std::move(roots)},
            {"totals",
                nlohmann::json{
                    {"all", bucket_json(census.total)},
                    {"byKind", buckets(census.by_kind)},
                    {"byArea", buckets(census.by_area)},
                    {"byManifest", buckets(census.by_manifest)},
                }},
            {"entries", std::move(entries)},
        };
    }

    std::optional<FolderCensus> folder_census_from_json(const nlohmann::json& value)
    {
        if (!value.is_object() || !value.contains("schema") || !value.at("schema").is_number_integer() ||
            value.at("schema").get<int>() != kFolderCensusSchema || !value.contains("entries") || !value.at("entries").is_array())
        {
            return std::nullopt;
        }
        FolderCensus census;
        if (const auto at = string_or_empty(value, "at"); !at.empty())
        {
            if (auto parsed = parse_storage_utc_timestamp(at); parsed)
            {
                census.at = *parsed;
            }
        }
        census.duration = std::chrono::milliseconds(value.value("durationMs", std::int64_t{0}));
        if (const auto roots = value.find("roots"); roots != value.end() && roots->is_array())
        {
            for (const auto& row : *roots)
            {
                if (!row.is_object())
                {
                    continue;
                }
                FolderCensusRootTotal total;
                total.root = string_or_empty(row, "root");
                total.path = path_from_utf8(string_or_empty(row, "path"));
                total.present = row.value("present", false);
                total.walk_errors = row.value("walkErrors", std::uint64_t{0});
                total.total = bucket_from_json(row).value_or(FolderCensusBucket{});
                census.roots.push_back(std::move(total));
            }
        }
        for (const auto& row : value.at("entries"))
        {
            if (!row.is_object() || !row.contains("path") || !row.at("path").is_string())
            {
                continue;
            }
            FolderCensusEntry entry;
            entry.root = string_or_empty(row, "root");
            entry.area = string_or_empty(row, "area");
            entry.name = string_or_empty(row, "name");
            entry.path = path_from_utf8(row.at("path").get<std::string>());
            entry.directory = row.value("dir", false);
            entry.link = row.value("link", false);
            entry.bytes = row.value("bytes", std::uint64_t{0});
            entry.files = row.value("files", std::uint64_t{0});
            entry.newest_mtime = row.value("newestMtime", std::int64_t{0});
            entry.walk_errors = row.value("walkErrors", std::uint64_t{0});
            entry.kind = string_or_empty(row, "kind");
            entry.manifest_status =
                string_or_empty(row, "manifest") == dir_manifest_status_name(DirManifestStatus::Manifested) ? DirManifestStatus::Manifested
                                                                                                            : DirManifestStatus::Unmanifested;
            entry.unmanifested_reason = entry.manifest_status == DirManifestStatus::Manifested
                ? UnmanifestedReason::None
                : parse_reason(string_or_empty(row, "reason")).value_or(UnmanifestedReason::Missing);
            entry.reason_detail = string_or_empty(row, "reasonDetail");
            if (entry.manifest_status == DirManifestStatus::Manifested)
            {
                DirManifest manifest;
                if (const auto kind = parse_dir_kind(entry.kind))
                {
                    manifest.kind = *kind;
                }
                if (const auto owner = row.find("owner"); owner != row.end() && owner->is_object())
                {
                    manifest.owner_session_id = string_or_empty(*owner, "sessionId");
                    manifest.owner_working_dir = string_or_empty(*owner, "workingDir");
                    manifest.workspace = string_or_empty(*owner, "workspace");
                    manifest.repo = string_or_empty(*owner, "repo");
                    manifest.task_id = string_or_empty(*owner, "taskId");
                }
                manifest.keep_until = string_or_empty(row, "keepUntil");
                manifest.created_at = string_or_empty(row, "createdAt");
                manifest.label = string_or_empty(row, "label");
                if (const auto made_by = parse_dir_made_by(string_or_empty(row, "madeBy")))
                {
                    manifest.made_by = *made_by;
                }
                entry.manifest = std::move(manifest);
            }
            entry.worktree = string_or_empty(row, "worktree");
            entry.sibling_of = string_or_empty(row, "siblingOf");
            census.entries.push_back(std::move(entry));
        }
        for (const auto& entry : census.entries)
        {
            add(census.total, entry);
            add(census.by_kind[entry.kind], entry);
            add(census.by_area[entry.root + ":" + entry.area], entry);
            if (entry.root == kRootBuild && entry.directory && !entry.link)
            {
                add(census.by_manifest[std::string(dir_manifest_status_name(entry.manifest_status))], entry);
            }
        }
        return census;
    }

    std::optional<FolderCensus> read_folder_census()
    {
        std::ifstream in(build_census_path(), std::ios::binary);
        if (!in)
        {
            return std::nullopt;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();
        const nlohmann::json object = nlohmann::json::parse(buffer.str(), nullptr, /*allow_exceptions=*/false);
        if (!object.is_object() || !object.contains("folders"))
        {
            return std::nullopt;
        }
        return folder_census_from_json(object.at("folders"));
    }

    std::string folder_census_path_key(const std::filesystem::path& path)
    {
        std::string text = utf8_string(path.lexically_normal());
        std::replace(text.begin(), text.end(), '\\', '/');
        while (text.size() > 1 && text.back() == '/')
        {
            text.pop_back();
        }
        return Platform::path_key(std::move(text));
    }

    std::map<std::string, const FolderCensusEntry*> index_folder_census(const FolderCensus& census)
    {
        std::map<std::string, const FolderCensusEntry*> index;
        for (const auto& entry : census.entries)
        {
            index.emplace(folder_census_path_key(entry.path), &entry);
        }
        return index;
    }

    std::optional<std::filesystem::path> git_toplevel_from_files(const std::filesystem::path& repo_root)
    {
        std::error_code abs_ec;
        std::filesystem::path current = std::filesystem::absolute(repo_root, abs_ec).lexically_normal();
        if (abs_ec)
        {
            current = repo_root.lexically_normal();
        }
        while (!current.empty())
        {
            const std::filesystem::path dot_git = current / ".git";
            std::error_code ec;
            const auto status = std::filesystem::status(dot_git, ec);
            if (!ec && std::filesystem::is_directory(status))
            {
                return current;
            }
            if (!ec && std::filesystem::is_regular_file(status))
            {
                // A linked worktree: "gitdir: <main>/.git/worktrees/<name>" -> <main>.
                const std::filesystem::path admin = linked_admin_dir_of(current);
                if (!admin.empty() && admin.parent_path().filename() == "worktrees" && admin.parent_path().parent_path().filename() == ".git")
                {
                    return admin.parent_path().parent_path().parent_path();
                }
                return current; // a gitfile we cannot read through: the checkout itself
            }
            const std::filesystem::path parent = current.parent_path();
            if (parent == current)
            {
                break;
            }
            current = parent;
        }
        return std::nullopt;
    }

    DistinctRepoRoots distinct_repo_roots_by_toplevel(const std::vector<std::filesystem::path>& repo_roots)
    {
        DistinctRepoRoots result;
        std::map<std::string, std::size_t> by_toplevel; // toplevel key -> index into result.roots
        std::vector<bool> is_own_toplevel;
        for (const auto& root : repo_roots)
        {
            const auto toplevel = git_toplevel_from_files(root);
            const std::string key = folder_census_path_key(toplevel.value_or(root));
            const bool own = toplevel && folder_census_path_key(*toplevel) == folder_census_path_key(root);
            const auto found = by_toplevel.find(key);
            if (found == by_toplevel.end())
            {
                by_toplevel.emplace(key, result.roots.size());
                result.roots.push_back(root);
                is_own_toplevel.push_back(own);
                continue;
            }
            if (own && !is_own_toplevel[found->second])
            {
                // The toplevel itself is registered: it replaces the nested root seen first.
                result.skipped.push_back(result.roots[found->second]);
                result.roots[found->second] = root;
                is_own_toplevel[found->second] = true;
                continue;
            }
            result.skipped.push_back(root);
        }
        return result;
    }

    WorktreesCensusPasses run_worktrees_census_passes(const std::vector<std::filesystem::path>& repo_roots,
        const std::vector<SessionAgeRecord>& records, SessionAgeReapOptions options, WorktreesCensusBounds bounds)
    {
        WorktreesCensusPasses result;
        options.dry_run = true;          // never anything else from a census
        options.include_unowned = false; // the unowned listing is the census', never a git spawn per tree
        const std::uint64_t spawns_before = git_spawns_on_this_thread();
        DistinctRepoRoots distinct = distinct_repo_roots_by_toplevel(repo_roots);
        result.skipped_roots = std::move(distinct.skipped);

        // ONE budget for the whole call. The lists are paid first (one per toplevel, never starved by
        // the statuses of an earlier toplevel); the `git status` budget is what the cap leaves.
        if (!bounds.out_of_time)
        {
            const auto deadline = std::chrono::steady_clock::now() + kWorktreesCensusGitTimeBound;
            bounds.out_of_time = [deadline] { return std::chrono::steady_clock::now() >= deadline; };
        }
        const std::uint64_t lists_paid = std::min<std::uint64_t>(bounds.max_git_spawns, distinct.roots.size());
        GitStatusBudget budget;
        budget.max_spawns = bounds.max_git_spawns - lists_paid;
        budget.out_of_time = bounds.out_of_time;
        options.git_status_budget = &budget;
        result.git_spawn_cap = bounds.max_git_spawns;
        result.git_time_bound_seconds = static_cast<std::uint64_t>(kWorktreesCensusGitTimeBound.count());

        std::uint64_t lists_taken = 0;
        for (const auto& repo_root : distinct.roots)
        {
            if (lists_taken >= lists_paid || budget.time_is_up())
            {
                result.roots_not_examined.push_back(repo_root);
                continue;
            }
            ++lists_taken;
            auto report = reap_terminal_session_worktrees(repo_root, records, options);
            if (!report)
            {
                result.repo_errors.push_back(utf8_string(repo_root) + ": " + report.error().message);
                continue;
            }
            result.not_examined += report->not_examined;
            result.sizes_not_measured += report->sizes_not_measured;
            result.reports.push_back(std::move(*report));
        }
        result.git_budgeted = lists_taken + budget.used;
        result.time_bound_passed = budget.time_exhausted;
        result.git_spawns = git_spawns_on_this_thread() - spawns_before;
        return result;
    }

    std::vector<UnownedTreeInput> unowned_trees_from_reports(const std::vector<SessionAgeReapReport>& reports)
    {
        std::vector<UnownedTreeInput> trees;
        std::unordered_set<std::string> seen;
        for (const auto& report : reports)
        {
            for (const auto& entry : report.entries)
            {
                if (!entry.unowned || entry.outside_root || !seen.insert(folder_census_path_key(entry.worktree_path)).second)
                {
                    continue;
                }
                trees.push_back(UnownedTreeInput{.worktree_path = entry.worktree_path, .branch = entry.branch});
            }
        }
        return trees;
    }

    UnownedListing build_unowned_listing(const std::optional<FolderCensus>& census, const std::vector<UnownedTreeInput>& unowned_trees,
        double idle_threshold_days, std::chrono::system_clock::time_point now)
    {
        UnownedListing listing;
        listing.census_available = census.has_value();
        if (census && census->at)
        {
            listing.census_at = format_system_time_utc(*census->at);
        }
        const auto index = census ? index_folder_census(*census) : std::map<std::string, const FolderCensusEntry*>{};
        const std::int64_t now_seconds = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
        const auto idle_of = [now_seconds](std::int64_t newest) -> std::optional<double> {
            if (newest <= 0)
            {
                return std::nullopt;
            }
            return std::max(0.0, static_cast<double>(now_seconds - newest) / 86400.0);
        };
        const auto state_of = [idle_threshold_days](const std::optional<double>& idle) -> std::string {
            if (!idle)
            {
                return "unknown";
            }
            return *idle < idle_threshold_days ? "young" : "idle";
        };
        const auto days_text = [](double days) {
            std::ostringstream text;
            text.setf(std::ios::fixed);
            text.precision(1);
            text << days << "d";
            return text.str();
        };

        std::unordered_set<std::string> seen;
        for (const auto& tree : unowned_trees)
        {
            if (!seen.insert(folder_census_path_key(tree.worktree_path)).second)
            {
                continue; // listed by two passes: once
            }
            UnownedListingRow row;
            row.what = "tree";
            row.path = tree.worktree_path;
            row.branch = tree.branch;
            row.build_dir = unowned_reap_build_dir(tree.worktree_path);
            // Age: the signals the reaper's own unowned rule reads (Worktree.cpp
            // unowned_worktree_idle_days) -- the checkout dir itself, its git
            // admin HEAD and logs/HEAD -- plus the build dir's newest file from
            // the census. NOT the newest file inside the checkout: the daemon
            // rewrites a sidecar into every checkout at its startup.
            std::int64_t newest = 0;
            const auto take_mtime = [&newest](const std::filesystem::path& path) {
                const NodeStat stat = stat_node(path);
                if (stat.exists)
                {
                    newest = std::max(newest, stat.mtime);
                }
            };
            take_mtime(tree.worktree_path);
            if (const auto admin = linked_admin_dir_of(tree.worktree_path); !admin.empty())
            {
                take_mtime(admin / "HEAD");
                take_mtime(admin / "logs" / "HEAD");
            }
            if (census)
            {
                if (const auto found = index.find(folder_census_path_key(tree.worktree_path)); found != index.end())
                {
                    row.checkout_bytes = found->second->bytes;
                    row.kind = found->second->kind;
                }
                if (!row.build_dir.empty())
                {
                    if (const auto found = index.find(folder_census_path_key(row.build_dir)); found != index.end())
                    {
                        row.build_bytes = found->second->bytes;
                        row.manifest = std::string(dir_manifest_status_name(found->second->manifest_status));
                        newest = std::max(newest, found->second->newest_mtime);
                    }
                    else
                    {
                        row.build_bytes = std::uint64_t{0}; // the census lists every folder it saw: absent = none on disk
                    }
                }
            }
            row.idle_days = census ? idle_of(newest) : std::nullopt;
            row.state = state_of(row.idle_days);
            row.reason = !census ? std::string("census unavailable -- sizes and age unknown")
                                 : "no session row owns it" + (row.idle_days ? "; idle " + days_text(*row.idle_days) : std::string()) +
                    " (census); uncommitted work, processes and branch reachability are checked by the reaper right before any delete, "
                    "not here";
            ++listing.trees;
            listing.trees_idle += row.state == "idle" ? 1 : 0;
            listing.tree_checkout_bytes += row.checkout_bytes.value_or(0);
            listing.tree_build_bytes += row.build_bytes.value_or(0);
            listing.rows.push_back(std::move(row));
        }

        if (census)
        {
            for (const auto& entry : census->entries)
            {
                if (entry.worktree != "orphan" || !seen.insert(folder_census_path_key(entry.path)).second)
                {
                    continue;
                }
                UnownedListingRow row;
                row.what = "orphan-build-dir";
                row.path = entry.path;
                row.build_dir = entry.path;
                row.build_bytes = entry.bytes;
                row.kind = entry.kind;
                row.manifest = std::string(dir_manifest_status_name(entry.manifest_status));
                row.idle_days = idle_of(entry.newest_mtime);
                row.state = is_hardcoded_protected_build_dir_slug(entry.name) ? std::string("protected") : state_of(row.idle_days);
                row.reason = row.state == "protected"
                    ? std::string("hardcoded protected slug (owner keep-list)")
                    : "no worktree named " + entry.name + " under the worktrees root" +
                        (row.idle_days ? "; idle " + days_text(*row.idle_days) : std::string()) + " (census)";
                ++listing.orphans;
                listing.orphans_idle += row.state == "idle" ? 1 : 0;
                listing.orphan_bytes += entry.bytes;
                listing.rows.push_back(std::move(row));
            }
        }
        return listing;
    }
} // namespace kaarne::Orchestrator
