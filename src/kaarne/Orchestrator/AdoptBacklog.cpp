// SPDX-License-Identifier: AGPL-3.0-or-later
// See AdoptBacklog.hpp.

#include "kaarne/Orchestrator/AdoptBacklog.hpp"

#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <set>
#include <sstream>
#include <system_error>

namespace kaarne::Orchestrator
{
    namespace
    {
        using Clock = std::chrono::system_clock;

        [[nodiscard]] std::string fold(std::string text)
        {
            return Platform::path_key_fold_ascii(std::move(text));
        }

        [[nodiscard]] std::string leaf_of(const std::string& utf8_path)
        {
            if (utf8_path.empty())
            {
                return {};
            }
            std::string text = utf8_path;
            std::replace(text.begin(), text.end(), '\\', '/');
            while (text.size() > 1 && text.back() == '/')
            {
                text.pop_back();
            }
            const std::size_t slash = text.rfind('/');
            return slash == std::string::npos ? text : text.substr(slash + 1);
        }

        [[nodiscard]] bool strictly_under(const std::filesystem::path& root, const std::filesystem::path& path)
        {
            if (root.empty() || path.empty())
            {
                return false;
            }
            const std::string root_key = folder_census_path_key(root);
            const std::string key = folder_census_path_key(path);
            return key.size() > root_key.size() + 1 && key.compare(0, root_key.size(), root_key) == 0 && key[root_key.size()] == '/';
        }

        [[nodiscard]] std::string format_bytes(std::uint64_t bytes)
        {
            char buffer[32];
            if (bytes >= (1ULL << 30))
            {
                std::snprintf(buffer, sizeof buffer, "%.2f GiB", static_cast<double>(bytes) / static_cast<double>(1ULL << 30));
            }
            else if (bytes >= (1ULL << 20))
            {
                std::snprintf(buffer, sizeof buffer, "%.1f MiB", static_cast<double>(bytes) / static_cast<double>(1ULL << 20));
            }
            else if (bytes >= (1ULL << 10))
            {
                std::snprintf(buffer, sizeof buffer, "%.1f KiB", static_cast<double>(bytes) / static_cast<double>(1ULL << 10));
            }
            else
            {
                std::snprintf(buffer, sizeof buffer, "%llu B", static_cast<unsigned long long>(bytes));
            }
            return buffer;
        }

        [[nodiscard]] std::string time_text(std::int64_t unix_seconds)
        {
            return unix_seconds <= 0 ? std::string("unknown") : format_dir_manifest_time(Clock::time_point{std::chrono::seconds{unix_seconds}});
        }

        [[nodiscard]] std::string age_text(std::chrono::seconds age)
        {
            const long long hours = std::chrono::duration_cast<std::chrono::hours>(age).count();
            if (hours >= 48)
            {
                return std::to_string(hours / 24) + " d";
            }
            return std::to_string(hours) + " h";
        }

        [[nodiscard]] std::string path_text(const FolderCensusEntry& entry)
        {
            std::string text = entry.area.empty() ? entry.name : entry.area + "/" + entry.name;
            return entry.root + ":" + text;
        }

        // Where this entry sits, reduced to what the name table keys on.
        [[nodiscard]] bool is_job_logs_area(const std::string& area_key)
        {
            return area_key.starts_with("jobs/") && area_key.find('/', 5) == std::string::npos;
        }

        [[nodiscard]] bool is_evidence_entry(const FolderCensusEntry& entry)
        {
            if (entry.manifest && entry.manifest->kind == DirKind::Evidence)
            {
                return true;
            }
            return fold(entry.area) == "evidence" || (entry.area.empty() && fold(entry.name) == "evidence");
        }

        // The kind the name table gives a build-root folder; nullopt = none.
        [[nodiscard]] std::optional<DirKind> kind_by_place(const FolderCensusEntry& entry)
        {
            const std::string area = fold(entry.area);
            if (area == "t")
            {
                return DirKind::TestScratch;
            }
            if (area == "tmp")
            {
                return fold(entry.name).starts_with("bj_") ? std::optional<DirKind>(DirKind::JobTemp) : std::nullopt;
            }
            if (is_job_logs_area(area))
            {
                return DirKind::JobLogs;
            }
            if (area == "scratch")
            {
                return DirKind::Scratch;
            }
            if (area == "extra-build")
            {
                return DirKind::ExtraBuild;
            }
            if (entry.worktree == "paired")
            {
                return DirKind::SessionBuild;
            }
            if (entry.worktree == "sibling")
            {
                return DirKind::ExtraBuild;
            }
            if (entry.worktree == "orphan")
            {
                return DirKind::Legacy;
            }
            return std::nullopt;
        }

        [[nodiscard]] AdoptRow skip(const FolderCensusEntry& entry, AdoptReason reason, std::string text)
        {
            AdoptRow row;
            row.entry = entry;
            row.action = AdoptAction::Skip;
            row.reason = reason;
            row.text = std::move(text);
            return row;
        }

        [[nodiscard]] std::string short_owner(const AdoptRow& row)
        {
            std::string out;
            if (!row.owner_session_id.empty())
            {
                out = row.owner_session_id.substr(0, std::min<std::size_t>(8, row.owner_session_id.size()));
            }
            const std::string leaf = leaf_of(utf8_string(row.owner_working_dir));
            if (!leaf.empty())
            {
                out += (out.empty() ? "" : "/") + leaf;
            }
            return out.empty() ? std::string("-") : out;
        }

        // The first path segment of an area ("jobs/Kaarne" -> "jobs").
        [[nodiscard]] std::string area_head(const std::string& area)
        {
            const std::size_t slash = area.find('/');
            return slash == std::string::npos ? area : area.substr(0, slash);
        }
    } // namespace

    std::string_view adopt_action_name(AdoptAction action) noexcept
    {
        return action == AdoptAction::Adopt ? "adopt" : "skip";
    }

    std::string_view adopt_reason_name(AdoptReason reason) noexcept
    {
        switch (reason)
        {
        case AdoptReason::Adopt: return "adopt";
        case AdoptReason::OutsideRoots: return "outside-roots";
        case AdoptReason::Link: return "link";
        case AdoptReason::LooseFile: return "loose-file";
        case AdoptReason::NotBuildFolder: return "not-a-build-folder";
        case AdoptReason::Evidence: return "evidence";
        case AdoptReason::AlreadyManifested: return "already-manifested";
        case AdoptReason::ManifestUnusable: return "manifest-unusable";
        case AdoptReason::SharedOutput: return "shared-output";
        case AdoptReason::KaarneMain: return "kaarne-main";
        case AdoptReason::ProtectedSlug: return "protected-slug";
        case AdoptReason::NoKind: return "no-kind";
        case AdoptReason::Live: return "live";
        case AdoptReason::Doubt: return "doubt";
        case AdoptReason::Young: return "young";
        }
        return "doubt";
    }

    std::span<const AdoptReason> all_adopt_reasons() noexcept
    {
        static constexpr std::array kAll{AdoptReason::Adopt, AdoptReason::OutsideRoots, AdoptReason::Link, AdoptReason::LooseFile,
            AdoptReason::NotBuildFolder, AdoptReason::Evidence, AdoptReason::AlreadyManifested, AdoptReason::ManifestUnusable,
            AdoptReason::SharedOutput, AdoptReason::KaarneMain, AdoptReason::ProtectedSlug, AdoptReason::NoKind, AdoptReason::Live,
            AdoptReason::Doubt, AdoptReason::Young};
        return kAll;
    }

    std::optional<std::chrono::seconds> adopt_retention_for(DirKind kind, const ReclaimRetention& retention) noexcept
    {
        const auto seconds = [](std::chrono::hours hours) { return std::chrono::duration_cast<std::chrono::seconds>(hours); };
        switch (kind)
        {
        case DirKind::ExtraBuild: return seconds(retention.extra_build);
        case DirKind::TestScratch: return seconds(retention.test_scratch);
        case DirKind::JobLogs: return seconds(retention.job_logs_idle);
        case DirKind::JobTemp: return seconds(retention.job_temp_idle);
        case DirKind::Scratch: return seconds(retention.scratch);
        case DirKind::Legacy: return seconds(retention.legacy_idle);
        case DirKind::SessionBuild:
        case DirKind::Evidence:
            return std::nullopt;
        }
        return std::nullopt;
    }

    AdoptRow decide_adopt(const FolderCensusEntry& entry, const ReclaimContext& context)
    {
        try
        {
            const FolderCensusRoots& roots = context.roots;
            const bool under_roots = strictly_under(roots.build_root, entry.path) || strictly_under(roots.worktrees_root, entry.path) ||
                strictly_under(roots.backups_dir, entry.path);
            if (!under_roots)
            {
                return skip(entry, AdoptReason::OutsideRoots, "not strictly under a root: never touched");
            }
            if (entry.link)
            {
                return skip(entry, AdoptReason::Link, "junction/symlink: never followed, never written through");
            }
            if (!entry.directory)
            {
                return skip(entry, AdoptReason::LooseFile, "loose file: a manifest goes into a folder");
            }
            if (entry.root != "build")
            {
                return skip(entry, AdoptReason::NotBuildFolder,
                    entry.root == "worktrees" ? "checkout under the worktrees root: its sources are not a build folder, no manifest goes in"
                                              : "not under the build root: listed only");
            }
            if (is_evidence_entry(entry))
            {
                return skip(entry, AdoptReason::Evidence, "evidence is never touched");
            }
            if (entry.manifest_status == DirManifestStatus::Manifested)
            {
                return skip(entry, AdoptReason::AlreadyManifested,
                    "already manifested" + (entry.manifest ? " (kind " + std::string(dir_kind_name(entry.manifest->kind)) + ", madeBy " +
                                                                 std::string(dir_made_by_name(entry.manifest->made_by)) + ")"
                                                           : std::string()));
            }
            if (entry.unmanifested_reason != UnmanifestedReason::Missing)
            {
                return skip(entry, AdoptReason::ManifestUnusable,
                    std::string("a ") + std::string(kDirManifestFileName) + " is there but unusable (" +
                        std::string(unmanifested_reason_name(entry.unmanifested_reason)) +
                        (entry.reason_detail.empty() ? std::string() : ": " + entry.reason_detail) + "): never overwritten, left for a human");
            }

            const std::string name_key = fold(entry.name);
            if (entry.area.empty() && (name_key.starts_with(".") || name_key.starts_with("cargo-target-") || name_key == "desktop"))
            {
                return skip(entry, AdoptReason::SharedOutput, "daemon-owned shared output (dot-dir / cargo target / desktop): not a session's folder");
            }
            if (!entry.worktree.empty() && name_key == fold(entry.area) + "-main")
            {
                return skip(entry, AdoptReason::KaarneMain, "the primary checkout's build dir (<repo>-main)");
            }
            for (const std::string& leaf : {entry.name, entry.sibling_of})
            {
                if (const auto slug = protected_slug_of(leaf))
                {
                    return skip(entry, AdoptReason::ProtectedSlug, "protected slug " + *slug + " (the owner's keep-list)");
                }
            }

            const std::optional<DirKind> kind = kind_by_place(entry);
            if (!kind)
            {
                return skip(entry, AdoptReason::NoKind, "nothing in the name table says what this folder is: listed only");
            }

            // Who it is for: the worktree (by working_dir) a build dir, a sibling or job logs belong to.
            std::filesystem::path owner_dir;
            std::string repo;
            if (*kind == DirKind::SessionBuild && !roots.worktrees_root.empty())
            {
                owner_dir = roots.worktrees_root / path_from_utf8(entry.area) / path_from_utf8(entry.name);
                repo = entry.area;
            }
            else if (*kind == DirKind::ExtraBuild && entry.worktree == "sibling" && !entry.sibling_of.empty() && !roots.worktrees_root.empty())
            {
                owner_dir = roots.worktrees_root / path_from_utf8(entry.area) / path_from_utf8(entry.sibling_of);
                repo = entry.area;
            }
            else if (*kind == DirKind::JobLogs && !roots.worktrees_root.empty())
            {
                repo = entry.area.size() > 5 ? entry.area.substr(5) : std::string();
                if (!repo.empty())
                {
                    owner_dir = roots.worktrees_root / path_from_utf8(repo) / path_from_utf8(entry.name);
                }
            }
            else if (*kind == DirKind::Legacy)
            {
                repo = entry.area;
            }

            ReclaimOwner owner;
            if (!owner_dir.empty())
            {
                const auto pid_alive = context.pid_alive ? context.pid_alive : std::function<bool(std::int64_t)>(is_local_pid_alive);
                owner = resolve_reclaim_owner(ReclaimOwnerQuery{.session_id = {}, .working_dir = owner_dir}, context.records, pid_alive);
            }

            // Live signals: the reclaim pass's own gathering, asked as for an extra build of the owning worktree
            // (a paired build dir is the build of that worktree itself; the checks are the same).
            FolderCensusEntry asked = entry;
            if (*kind == DirKind::SessionBuild)
            {
                asked.worktree = "sibling";
                asked.sibling_of = entry.name;
            }
            const ReclaimInput input = build_reclaim_input(asked, context);
            if (input.live_reference)
            {
                return skip(entry, AdoptReason::Live, "live: " + *input.live_reference);
            }
            if (owner.state == ReclaimOwnerState::Live)
            {
                return skip(entry, AdoptReason::Live, "live: " + owner.detail);
            }
            if (owner.state == ReclaimOwnerState::Doubt)
            {
                return skip(entry, AdoptReason::Doubt, "owner session rows cannot be read: " + owner.detail);
            }
            if (entry.walk_errors > 0)
            {
                return skip(entry, AdoptReason::Doubt,
                    std::to_string(entry.walk_errors) + " entries could not be read while sizing: size and newest write are unreliable");
            }
            if (entry.newest_mtime <= 0)
            {
                return skip(entry, AdoptReason::Doubt, "no write time could be read");
            }
            const Clock::time_point newest{std::chrono::seconds{entry.newest_mtime}};
            const std::chrono::seconds idle = std::max(std::chrono::seconds{0}, std::chrono::duration_cast<std::chrono::seconds>(context.now - newest));
            if (idle < context.retention.unmanifested_min_idle)
            {
                return skip(entry, AdoptReason::Young,
                    "written " + age_text(idle) + " ago (< " + age_text(std::chrono::duration_cast<std::chrono::seconds>(context.retention.unmanifested_min_idle)) +
                        "): too recent to adopt, a later run will");
            }

            AdoptRow row;
            row.entry = entry;
            row.action = AdoptAction::Adopt;
            row.reason = AdoptReason::Adopt;
            row.kind = kind;
            row.owner_working_dir = owner_dir;
            if (owner.state == ReclaimOwnerState::Terminal)
            {
                row.owner_session_id = owner.session_id;
            }
            row.repo = repo;
            row.label = entry.name;
            if (const auto retention = adopt_retention_for(*kind, context.retention))
            {
                row.keep_until = newest + *retention;
            }
            row.text = "would write " + std::string(kDirManifestFileName) + " (madeBy adopted, kind " + std::string(dir_kind_name(*kind)) + ")";
            return row;
        }
        catch (const std::exception& error)
        {
            return skip(entry, AdoptReason::Doubt, std::string("could not be decided: ") + error.what());
        }
        catch (...)
        {
            return skip(entry, AdoptReason::Doubt, "could not be decided");
        }
    }

    AdoptPlan build_adopt_plan(const FolderCensus& census, const ReclaimContext& context)
    {
        AdoptPlan plan;
        plan.at = context.now;
        plan.census_at = census.at;
        plan.rows.reserve(census.entries.size());
        std::map<std::string, AdoptRootAccount> accounts;
        std::map<std::string, std::set<std::string>> top_names; // root -> folded top-level names an entry explains
        std::uint64_t row_bytes = 0;
        for (const FolderCensusEntry& entry : census.entries)
        {
            AdoptRow row = decide_adopt(entry, context);
            plan.total.entries += 1;
            plan.total.bytes += entry.bytes;
            row_bytes += entry.bytes;
            AdoptBucket& side = row.action == AdoptAction::Adopt ? plan.adopt : plan.skip;
            side.entries += 1;
            side.bytes += entry.bytes;
            AdoptBucket& reason = plan.by_reason[std::string(adopt_reason_name(row.reason))];
            reason.entries += 1;
            reason.bytes += entry.bytes;
            if (row.action == AdoptAction::Adopt && row.kind)
            {
                AdoptBucket& by_kind = plan.by_kind[std::string(dir_kind_name(*row.kind))];
                by_kind.entries += 1;
                by_kind.bytes += entry.bytes;
            }
            AdoptRootAccount& account = accounts[entry.root];
            account.entries += 1;
            account.bytes += entry.bytes;
            top_names[entry.root].insert(fold(entry.area.empty() ? entry.name : area_head(entry.area)));
            plan.rows.push_back(std::move(row));
        }

        // Per root: the census' own total, then every top-level child of the root on disk.
        for (const FolderCensusRootTotal& total : census.roots)
        {
            if (total.path.empty())
            {
                continue; // a root that is not censused (the backups dir here)
            }
            AdoptRootAccount& account = accounts[total.root];
            account.root = total.root;
            account.path = total.path;
            account.present = total.present;
            account.census_bytes = total.total.bytes;
            if (!total.present)
            {
                continue;
            }
            std::error_code ec;
            std::filesystem::directory_iterator it(total.path, ec);
            if (ec)
            {
                account.unexplained.push_back("(the root's children could not be listed: " + ec.message() + ")");
                continue;
            }
            const std::set<std::string>& explained = top_names[total.root];
            for (const std::filesystem::directory_iterator end; it != end; it.increment(ec))
            {
                if (ec)
                {
                    account.unexplained.push_back("(listing stopped: " + ec.message() + ")");
                    break;
                }
                ++account.top_level_children;
                const std::string name = utf8_string(it->path().filename());
                if (explained.count(fold(name)) != 0)
                {
                    ++account.explained_children;
                    continue;
                }
                // An empty container (t/, tmp/ ... with no children) has no entry and holds nothing.
                std::error_code empty_ec;
                const bool link = is_reparse_point(it->path());
                const bool empty_dir = !link && it->is_directory(empty_ec) && !empty_ec && std::filesystem::is_empty(it->path(), empty_ec) && !empty_ec;
                if (empty_dir)
                {
                    ++account.explained_children;
                    continue;
                }
                account.unexplained.push_back(name);
            }
        }
        for (auto& [root, account] : accounts)
        {
            if (account.root.empty())
            {
                account.root = root; // an entry's root the census totals did not list
            }
            plan.unexplained_children += account.unexplained.size();
            plan.accounts.push_back(std::move(account));
        }
        plan.unexplained_entries = census.entries.size() > plan.rows.size() ? census.entries.size() - plan.rows.size() : 0;
        plan.unexplained_bytes = census.total.bytes > row_bytes ? census.total.bytes - row_bytes : row_bytes - census.total.bytes;
        return plan;
    }

    DirManifestSpec adopt_manifest_spec(const AdoptRow& row, std::chrono::system_clock::time_point now)
    {
        DirManifestSpec spec;
        spec.kind = row.kind.value_or(DirKind::Legacy);
        spec.made_by = DirMadeBy::Adopted;
        spec.owner_session_id = row.owner_session_id;
        spec.owner_working_dir = row.owner_working_dir;
        spec.repo = row.repo;
        spec.label = row.label;
        if (row.keep_until)
        {
            spec.keep_for = std::chrono::duration_cast<std::chrono::seconds>(*row.keep_until - now);
        }
        return spec;
    }

    AdoptResult apply_adopt_plan(const AdoptPlan& plan, const ReclaimContext& context, const AdoptHooks& hooks)
    {
        AdoptResult result;
        ReclaimContext fresh = context;
        using Steady = std::chrono::steady_clock;
        std::optional<Steady::time_point> refreshed_at;

        const auto refuse = [&](const AdoptRow& row, std::string text) {
            ++result.refused;
            result.lines.push_back(AdoptWriteLine{row.entry.path, "refused", std::move(text)});
        };

        for (const AdoptRow& row : plan.rows)
        {
            if (row.action != AdoptAction::Adopt)
            {
                continue;
            }
            try
            {
                if (hooks.should_stop && hooks.should_stop())
                {
                    ++result.stopped;
                    result.lines.push_back(AdoptWriteLine{row.entry.path, "stopped", "stopped before this folder"});
                    continue;
                }
                const std::filesystem::path& path = row.entry.path;

                // ---- the path: strictly under the BUILD root, no link in any parent, not itself a link ----
                if (!strictly_under(context.roots.build_root, path))
                {
                    refuse(row, "not strictly under the build root");
                    continue;
                }
                bool link_in_parent = false;
                for (std::filesystem::path parent = path.parent_path(); strictly_under(context.roots.build_root, parent); parent = parent.parent_path())
                {
                    if (is_reparse_point(parent))
                    {
                        link_in_parent = true;
                        break;
                    }
                }
                if (link_in_parent)
                {
                    refuse(row, "a parent folder is a junction/symlink: not written through");
                    continue;
                }
                if (is_reparse_point(path))
                {
                    refuse(row, "the folder is a junction/symlink now: not written through");
                    continue;
                }
                std::error_code ec;
                if (!std::filesystem::is_directory(path, ec) || ec)
                {
                    refuse(row, "the folder is gone");
                    continue;
                }

                // ---- fresh session rows and live signals (at most every refresh_every) ----
                const auto steady_now = Steady::now();
                if (!refreshed_at || hooks.refresh_every.count() <= 0 || steady_now - *refreshed_at >= hooks.refresh_every)
                {
                    if (hooks.refresh_records)
                    {
                        auto records = hooks.refresh_records();
                        if (!records)
                        {
                            refuse(row, "the session rows could not be re-read");
                            continue;
                        }
                        fresh.records = std::move(*records);
                    }
                    if (hooks.refresh_live)
                    {
                        auto live = hooks.refresh_live();
                        if (!live)
                        {
                            refuse(row, "the live signals could not be re-read");
                            continue;
                        }
                        fresh.live = std::move(*live);
                    }
                    refreshed_at = steady_now;
                }
                const Clock::time_point now_raw = hooks.now ? hooks.now() : context.now;
                const Clock::time_point now = std::chrono::floor<std::chrono::seconds>(now_raw);
                fresh.now = now_raw;

                // ---- the folder, re-read from disk and re-decided ----
                FolderCensusEntry again = census_folder_entry(row.entry.root, row.entry.area, path);
                again.worktree = row.entry.worktree;
                again.sibling_of = row.entry.sibling_of;
                const AdoptRow decided = decide_adopt(again, fresh);
                if (decided.action != AdoptAction::Adopt)
                {
                    refuse(row, std::string(adopt_reason_name(decided.reason)) + ": " + decided.text);
                    continue;
                }
                // The file must still not exist at all (a corrupt one is a human's, never overwritten).
                std::error_code file_ec;
                const auto file_status = std::filesystem::symlink_status(path / std::string(kDirManifestFileName), file_ec);
                if (std::filesystem::exists(file_status))
                {
                    refuse(row, std::string(kDirManifestFileName) + " appeared meanwhile");
                    continue;
                }

                const DirManifestSpec spec = adopt_manifest_spec(decided, now);
                const DirManifestWrite write = hooks.write ? hooks.write(path, spec, now) : write_dir_manifest_if_absent(path, spec, now);
                switch (write.outcome)
                {
                case DirManifestWriteOutcome::Written:
                    result.written.entries += 1;
                    result.written.bytes += again.bytes;
                    result.lines.push_back(AdoptWriteLine{path, "written",
                        "kind " + std::string(dir_kind_name(decided.kind.value_or(DirKind::Legacy))) + ", owner " + short_owner(decided) +
                            ", keepUntil " + (decided.keep_until ? format_dir_manifest_time(*decided.keep_until) : std::string("none"))});
                    break;
                case DirManifestWriteOutcome::Replaced:
                    result.written.entries += 1;
                    result.written.bytes += again.bytes;
                    result.lines.push_back(AdoptWriteLine{path, "written", "replaced an unusable manifest that appeared meanwhile"});
                    break;
                case DirManifestWriteOutcome::AlreadyPresent:
                    refuse(row, "a valid manifest appeared meanwhile: left untouched");
                    break;
                case DirManifestWriteOutcome::Failed:
                    ++result.failed;
                    result.lines.push_back(AdoptWriteLine{path, "failed", write.error});
                    break;
                }
            }
            catch (const std::exception& error)
            {
                ++result.failed;
                result.lines.push_back(AdoptWriteLine{row.entry.path, "failed", error.what()});
            }
            catch (...)
            {
                ++result.failed;
                result.lines.push_back(AdoptWriteLine{row.entry.path, "failed", "unknown error"});
            }
        }
        return result;
    }

    std::vector<std::string> format_adopt_plan(const AdoptPlan& plan, bool dry_run)
    {
        std::vector<std::string> lines;
        std::ostringstream head;
        head << "adopt-build-folders: " << plan.total.entries << " folder(s) and file(s) across " << plan.accounts.size() << " root(s)";
        if (plan.census_at)
        {
            head << ", walked at " << format_dir_manifest_time(*plan.census_at);
        }
        lines.push_back(head.str());
        lines.push_back("columns: verdict | place | kind (census -> adopted) | owner | size | newest write | keepUntil | what or why");
        for (const AdoptRow& row : plan.rows)
        {
            std::ostringstream line;
            const bool adopt = row.action == AdoptAction::Adopt;
            line << (adopt ? "ADOPT" : "skip:" + std::string(adopt_reason_name(row.reason))) << " | " << path_text(row.entry) << " | "
                 << row.entry.kind;
            if (adopt && row.kind)
            {
                line << " -> " << dir_kind_name(*row.kind);
            }
            line << " | " << (adopt ? short_owner(row) : std::string("-")) << " | ";
            if (row.entry.directory && !row.entry.link)
            {
                line << format_bytes(row.entry.bytes);
            }
            else
            {
                line << (row.entry.link ? "link" : format_bytes(row.entry.bytes));
            }
            line << " | " << time_text(row.entry.newest_mtime) << " | "
                 << (adopt ? (row.keep_until ? format_dir_manifest_time(*row.keep_until) : std::string("none")) : std::string("-")) << " | "
                 << row.text;
            lines.push_back(line.str());
        }

        lines.push_back("---");
        lines.push_back("total: " + std::to_string(plan.total.entries) + " entries, " + std::to_string(plan.total.bytes) + " B (" +
            format_bytes(plan.total.bytes) + ")");
        lines.push_back("adopt: " + std::to_string(plan.adopt.entries) + " entries, " + format_bytes(plan.adopt.bytes) + "; skip: " +
            std::to_string(plan.skip.entries) + " entries, " + format_bytes(plan.skip.bytes));
        for (const AdoptReason reason : all_adopt_reasons())
        {
            const auto found = plan.by_reason.find(std::string(adopt_reason_name(reason)));
            if (found != plan.by_reason.end())
            {
                lines.push_back("  " + std::string(adopt_reason_name(reason)) + ": " + std::to_string(found->second.entries) + " entries, " +
                    format_bytes(found->second.bytes));
            }
        }
        for (const auto& [kind, bucket] : plan.by_kind)
        {
            lines.push_back("  adopt as " + kind + ": " + std::to_string(bucket.entries) + " entries, " + format_bytes(bucket.bytes));
        }
        for (const AdoptRootAccount& account : plan.accounts)
        {
            std::ostringstream line;
            line << "root " << account.root << " (" << utf8_string(account.path) << (account.present ? "" : ", absent") << "): " << account.entries
                 << " entries, " << account.bytes << " B = census total " << account.census_bytes << " B; " << account.top_level_children
                 << " top-level children, " << account.explained_children << " explained, " << account.unexplained.size() << " unexplained";
            lines.push_back(line.str());
            for (const std::string& name : account.unexplained)
            {
                lines.push_back("  UNEXPLAINED: " + name);
            }
        }
        lines.push_back("unexplained remainder: " + std::to_string(plan.unexplained_entries) + " entries, " + std::to_string(plan.unexplained_bytes) +
            " B, " + std::to_string(plan.unexplained_children) + " top-level children" + (plan.remainder_is_zero() ? " (zero)" : " (NOT ZERO)"));
        lines.push_back(dry_run ? "dry run: nothing was written. Run again with --confirm to write " + std::to_string(plan.adopt.entries) + " manifest(s)."
                                : "confirm: writing " + std::to_string(plan.adopt.entries) + " manifest(s) now.");
        return lines;
    }

    std::vector<std::string> format_adopt_result(const AdoptResult& result)
    {
        std::vector<std::string> lines;
        for (const AdoptWriteLine& line : result.lines)
        {
            lines.push_back(line.outcome + " | " + utf8_string(line.path) + " | " + line.text);
        }
        lines.push_back("written: " + std::to_string(result.written.entries) + " manifest(s) (" + format_bytes(result.written.bytes) +
            " of folders); refused: " + std::to_string(result.refused) + "; failed: " + std::to_string(result.failed) +
            (result.stopped > 0 ? "; stopped: " + std::to_string(result.stopped) : std::string()) + ". Nothing was deleted.");
        return lines;
    }
} // namespace kaarne::Orchestrator
