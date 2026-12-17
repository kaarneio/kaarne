// SPDX-License-Identifier: AGPL-3.0-or-later
// See ReclaimTick.hpp.

#include "kaarne/Orchestrator/ReclaimTick.hpp"

#include "kaarne/Orchestrator/DirManifest.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <system_error>

namespace kaarne::Orchestrator
{
    namespace
    {
        [[nodiscard]] std::string fold(std::string text)
        {
            return Platform::path_key_fold_ascii(std::move(text));
        }

        // Case-folded, '/'-separated (the census path key rule).
        [[nodiscard]] std::string slash_fold(std::string text)
        {
            std::replace(text.begin(), text.end(), '\\', '/');
            return fold(std::move(text));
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

        [[nodiscard]] bool name_char(char c)
        {
            return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '.' || c == '-';
        }

        // `needle` (folded, '/'-separated) occurs in `haystack` and is not just the start of a longer name.
        [[nodiscard]] bool names_path(const std::string& haystack, const std::string& needle)
        {
            if (needle.size() < 6)
            {
                return false;
            }
            for (std::size_t from = 0; from < haystack.size();)
            {
                const std::size_t at = haystack.find(needle, from);
                if (at == std::string::npos)
                {
                    return false;
                }
                const std::size_t end = at + needle.size();
                if (end >= haystack.size() || !name_char(haystack[end]))
                {
                    return true;
                }
                from = at + 1;
            }
            return false;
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

        [[nodiscard]] ReclaimTristate default_dir_exists(const std::filesystem::path& path)
        {
            std::error_code ec;
            const bool exists = std::filesystem::exists(path, ec);
            if (ec)
            {
                return ReclaimTristate::Unknown;
            }
            return exists ? ReclaimTristate::Yes : ReclaimTristate::No;
        }

        [[nodiscard]] std::optional<std::string> default_lock_held(const std::filesystem::path& dir)
        {
            if (cmake_build_lock_held(dir))
            {
                return std::string("lock file .ninja_lock is held open");
            }
            if (cargo_target_lock_held(dir))
            {
                return std::string("a .cargo-lock is held open");
            }
            return std::nullopt;
        }

        [[nodiscard]] std::string short_text(const std::string& text, std::size_t max)
        {
            return text.size() <= max ? text : text.substr(0, max) + "...";
        }

        [[nodiscard]] std::string owner_text(const FolderCensusEntry& entry, const ReclaimInput& input)
        {
            if (input.manifest)
            {
                std::string out;
                if (!input.manifest->owner_session_id.empty())
                {
                    out = input.manifest->owner_session_id.substr(0, std::min<std::size_t>(8, input.manifest->owner_session_id.size()));
                }
                const std::string leaf = leaf_of(input.manifest->owner_working_dir);
                if (!leaf.empty())
                {
                    out += (out.empty() ? "" : "/") + leaf;
                }
                if (out.empty() && !input.manifest->label.empty())
                {
                    out = "label " + input.manifest->label;
                }
                return out.empty() ? std::string("manifest(no owner)") : out;
            }
            if (!input.owner.session_id.empty())
            {
                return input.owner.session_id.substr(0, std::min<std::size_t>(8, input.owner.session_id.size()));
            }
            if (entry.worktree == "paired")
            {
                return "worktree " + entry.name;
            }
            if (entry.worktree == "sibling" && !entry.sibling_of.empty())
            {
                return "worktree " + entry.sibling_of;
            }
            return "-";
        }

        [[nodiscard]] int action_rank(const ReclaimListingRow& row)
        {
            if (row.action == ReclaimAction::Reclaim)
            {
                return 0;
            }
            return row.would_reclaim ? 1 : 2;
        }

        void add(ReclaimBucket& bucket, std::uint64_t bytes)
        {
            ++bucket.entries;
            bucket.bytes += bytes;
        }

        [[nodiscard]] nlohmann::json bucket_json(const ReclaimBucket& bucket)
        {
            return nlohmann::json{{"entries", bucket.entries}, {"bytes", bucket.bytes}};
        }

        [[nodiscard]] std::string iso_or_empty(const std::optional<std::chrono::system_clock::time_point>& time)
        {
            return time ? format_system_time_utc(*time) : std::string();
        }
    } // namespace

    ReclaimSwitches resolve_reclaim_switches()
    {
        ReclaimSwitches switches;
        switches.job_temp = resolve_reclaim_switch("job_temp").value;
        switches.job_logs = resolve_reclaim_switch("job_logs").value;
        switches.test_scratch = resolve_reclaim_switch("test_scratch").value;
        switches.scratch = resolve_reclaim_switch("scratch").value;
        switches.extra_build = resolve_reclaim_switch("extra_build").value;
        switches.legacy = resolve_reclaim_switch("legacy").value;
        switches.unmanifested = resolve_reclaim_switch("unmanifested").value;
        return switches;
    }

    std::string format_reclaim_switches(const ReclaimSwitches& switches)
    {
        const auto onoff = [](bool value) { return value ? "on" : "off"; };
        return std::string("job_temp=") + onoff(switches.job_temp) + " job_logs=" + onoff(switches.job_logs) +
            " test_scratch=" + onoff(switches.test_scratch) + " scratch=" + onoff(switches.scratch) +
            " extra_build=" + onoff(switches.extra_build) + " legacy=" + onoff(switches.legacy) +
            " unmanifested=" + onoff(switches.unmanifested);
    }

    ReclaimLiveSignals gather_reclaim_live_signals(
        const std::filesystem::path& build_root, std::optional<std::vector<std::pair<std::string, std::string>>> active_jobs)
    {
        ReclaimLiveSignals live;
        if (active_jobs)
        {
            live.active_jobs = std::move(*active_jobs);
            live.active_jobs_known = true;
        }
        if (!build_root.empty())
        {
            const std::filesystem::path gate = build_root / ".gate-lock";
            std::error_code ec;
            if (std::filesystem::exists(gate, ec) && !ec)
            {
                live.gate_present = true;
                std::ifstream in(gate / "owner.txt", std::ios::binary);
                if (in)
                {
                    std::ostringstream text;
                    text << in.rdbuf();
                    live.gate_owner_text = fold(text.str());
                }
            }
        }
        try
        {
            for (const auto& process : Platform::snapshot_processes(/*details=*/true))
            {
                if (process.command_line.empty() && process.image.empty())
                {
                    continue;
                }
                live.processes.emplace_back(process.pid, slash_fold(process.image + " " + process.command_line));
            }
            live.processes_known = true;
        }
        catch (...)
        {
            live.processes.clear();
            live.processes_known = false;
        }
        return live;
    }

    std::optional<std::string> protected_slug_of(const std::string& leaf)
    {
        if (leaf.empty())
        {
            return std::nullopt;
        }
        if (is_hardcoded_protected_build_dir_slug(leaf))
        {
            return leaf;
        }
        for (std::size_t dash = leaf.find('-'); dash != std::string::npos; dash = leaf.find('-', dash + 1))
        {
            const std::string prefix = leaf.substr(0, dash);
            if (is_hardcoded_protected_build_dir_slug(prefix))
            {
                return prefix;
            }
        }
        return std::nullopt;
    }

    ReclaimInput build_reclaim_input(const FolderCensusEntry& entry, const ReclaimContext& context)
    {
        ReclaimInput input;
        input.root = entry.root;
        input.area = entry.area;
        input.name = entry.name;
        input.path = entry.path;
        input.directory = entry.directory;
        input.link = entry.link;
        input.bytes = entry.bytes;
        input.newest_mtime = entry.newest_mtime;
        input.walk_errors = entry.walk_errors;
        input.census_kind = entry.kind;
        if (entry.manifest_status == DirManifestStatus::Manifested && entry.manifest)
        {
            input.manifest = entry.manifest;
        }
        else if (entry.directory && !entry.link)
        {
            input.unmanifested_reason = std::string(unmanifested_reason_name(entry.unmanifested_reason)) +
                (entry.reason_detail.empty() ? std::string() : ": " + entry.reason_detail);
        }
        input.worktree_pairing = entry.worktree;
        input.sibling_of = entry.sibling_of;
        input.switches = context.switches;
        input.retention = context.retention;
        input.now = context.now;

        const FolderCensusRoots& roots = context.roots;
        input.under_roots = strictly_under(roots.build_root, entry.path) || strictly_under(roots.worktrees_root, entry.path) ||
            strictly_under(roots.backups_dir, entry.path);

        // Protected slugs: the folder's own leaf, the worktree a sibling belongs to, the owner worktree.
        const std::string owner_dir = input.manifest ? input.manifest->owner_working_dir : std::string();
        for (const std::string& leaf : {entry.name, entry.sibling_of, leaf_of(owner_dir)})
        {
            if (const auto slug = protected_slug_of(leaf))
            {
                input.protected_slug = true;
                input.protected_detail = *slug;
                break;
            }
        }

        const auto pid_alive = context.pid_alive ? context.pid_alive : std::function<bool(std::int64_t)>(is_local_pid_alive);
        const auto dir_exists = context.dir_exists ? context.dir_exists : std::function<ReclaimTristate(const std::filesystem::path&)>(default_dir_exists);
        const ReclaimClass reclaim_class = reclaim_class_of(input);

        // Owner: joined by session id or working_dir, never by this folder's name.
        if (entry.root == "worktrees" && entry.kind == "worktree")
        {
            input.owner = resolve_reclaim_owner(ReclaimOwnerQuery{.session_id = {}, .working_dir = entry.path}, context.records, pid_alive);
        }
        else if (reclaim_class == ReclaimClass::ExtraBuild || reclaim_class == ReclaimClass::TestScratch ||
            reclaim_class == ReclaimClass::Scratch || reclaim_class == ReclaimClass::Legacy)
        {
            ReclaimOwnerQuery query;
            if (input.manifest)
            {
                query.session_id = input.manifest->owner_session_id;
                if (!input.manifest->owner_working_dir.empty())
                {
                    query.working_dir = path_from_utf8(input.manifest->owner_working_dir);
                }
            }
            else if (entry.worktree == "sibling" && !entry.sibling_of.empty() && !roots.worktrees_root.empty())
            {
                // The daemon names a configuration build `<worktree build dir>-<config>`: its owner is the
                // session whose working_dir is that worktree.
                query.working_dir = roots.worktrees_root / path_from_utf8(entry.area) / path_from_utf8(entry.sibling_of);
            }
            input.owner = resolve_reclaim_owner(query, context.records, pid_alive);
        }

        // Job logs: does the worktree they belong to still exist?
        if (reclaim_class == ReclaimClass::JobLogs)
        {
            const std::string slot = entry.area.size() > 5 ? entry.area.substr(5) : std::string();
            const std::string name_key = fold(entry.name);
            if (!slot.empty() && (name_key == fold(slot) || name_key == fold(slot) + "-main"))
            {
                input.worktree_exists = ReclaimTristate::Yes; // the primary checkout's own logs
            }
            else if (input.manifest && !input.manifest->owner_working_dir.empty())
            {
                input.worktree_exists = dir_exists(path_from_utf8(input.manifest->owner_working_dir));
            }
            else if (!slot.empty() && !roots.worktrees_root.empty())
            {
                input.worktree_exists = dir_exists(roots.worktrees_root / path_from_utf8(slot) / path_from_utf8(entry.name));
            }
        }

        // Live signals: only for a class the reclaim decision could reclaim (everything else is kept anyway).
        if (reclaim_class != ReclaimClass::None && entry.directory && !entry.link)
        {
            const auto lock_held = context.lock_held ? context.lock_held : std::function<std::optional<std::string>(const std::filesystem::path&)>(default_lock_held);
            std::optional<std::string> live = lock_held(entry.path);

            const std::string job_label = input.manifest && input.manifest->kind == DirKind::JobTemp ? input.manifest->label : std::string();
            if (!live && reclaim_class == ReclaimClass::JobTemp)
            {
                if (!context.live.active_jobs_known)
                {
                    live = std::string("the build job rows could not be read: treated as a running job");
                }
                else
                {
                    const std::string name_key = fold(entry.name);
                    for (const auto& [job_id, status] : context.live.active_jobs)
                    {
                        if ((!job_label.empty() && job_id == job_label) || fold(job_id.substr(0, std::min<std::size_t>(11, job_id.size()))) == name_key)
                        {
                            live = "build job " + job_id + " is " + status;
                            break;
                        }
                    }
                }
            }
            if (!live && context.live.gate_present)
            {
                std::vector<std::string> tokens{fold(entry.name), fold(leaf_of(owner_dir)), fold(job_label)};
                if (input.manifest)
                {
                    tokens.push_back(fold(input.manifest->owner_session_id));
                }
                for (const std::string& token : tokens)
                {
                    if (token.size() >= 6 && context.live.gate_owner_text.find(token) != std::string::npos)
                    {
                        live = "the gate lock owner names it (" + short_text(context.live.gate_owner_text, 120) + ")";
                        break;
                    }
                }
            }
            if (!live)
            {
                if (!context.live.processes_known)
                {
                    live = std::string("no process snapshot could be taken: treated as in use");
                }
                else
                {
                    const std::string needle = folder_census_path_key(entry.path);
                    for (const auto& [pid, text] : context.live.processes)
                    {
                        if (names_path(text, needle))
                        {
                            live = "process " + std::to_string(pid) + " names it on its command line";
                            break;
                        }
                    }
                }
            }
            input.live_reference = std::move(live);
        }
        return input;
    }

    ReclaimListing build_reclaim_listing(const FolderCensus& census, const ReclaimContext& context)
    {
        ReclaimListing listing;
        listing.at = context.now;
        listing.census_at = census.at;
        listing.switches = context.switches;
        listing.rows.reserve(census.entries.size());
        for (const FolderCensusEntry& entry : census.entries)
        {
            const ReclaimInput input = build_reclaim_input(entry, context);
            const ReclaimDecision decision = decide_reclaim(input);
            ReclaimListingRow row;
            row.root = entry.root;
            row.area = entry.area;
            row.name = entry.name;
            row.path = entry.path;
            row.census_kind = entry.kind;
            row.worktree_pairing = entry.worktree;
            row.sibling_of = entry.sibling_of;
            row.reclaim_class = std::string(reclaim_class_name(decision.reclaim_class));
            row.owner = owner_text(entry, input);
            row.bytes = entry.bytes;
            row.newest_mtime = entry.newest_mtime;
            row.action = decision.action;
            row.reason = decision.reason;
            row.text = decision.text;
            row.order_group = decision.order_group;
            row.would_reclaim = decision.would_reclaim;
            row.unmanifested = decision.unmanifested;
            listing.rows.push_back(std::move(row));
        }
        std::stable_sort(listing.rows.begin(), listing.rows.end(), [](const ReclaimListingRow& a, const ReclaimListingRow& b) {
            const int rank_a = action_rank(a);
            const int rank_b = action_rank(b);
            if (rank_a != rank_b)
            {
                return rank_a < rank_b;
            }
            if (a.order_group != b.order_group)
            {
                return a.order_group < b.order_group;
            }
            if (rank_a < 2 && a.newest_mtime != b.newest_mtime)
            {
                return a.newest_mtime < b.newest_mtime; // oldest write first
            }
            return folder_census_path_key(a.path) < folder_census_path_key(b.path);
        });
        for (const ReclaimListingRow& row : listing.rows)
        {
            add(listing.total, row.bytes);
            add(listing.by_action[std::string(reclaim_action_name(row.action))], row.bytes);
            add(listing.by_reason[std::string(reclaim_reason_name(row.reason))], row.bytes);
            if (row.action == ReclaimAction::Reclaim)
            {
                add(listing.reclaim_now, row.bytes);
            }
            if (row.would_reclaim)
            {
                add(listing.would_reclaim, row.bytes);
                add(listing.by_class[row.reclaim_class], row.bytes);
            }
        }
        return listing;
    }

    // ---- budget + free-space floor ------------------------------------------------------

    std::string_view reclaim_budget_tier_name(ReclaimBudgetTier tier) noexcept
    {
        switch (tier)
        {
        case ReclaimBudgetTier::ExpiredManifest: return "expired-manifest";
        case ReclaimBudgetTier::Unmanifested: return "unmanifested";
        case ReclaimBudgetTier::ExtraBuildLru: return "extra-build-lru";
        }
        return "expired-manifest";
    }

    bool reclaim_row_is_evidence(const ReclaimListingRow& row)
    {
        if (row.reason == ReclaimReason::Evidence || row.census_kind == "evidence")
        {
            return true;
        }
        if (row.root != "build")
        {
            return false;
        }
        const std::string area = slash_fold(row.area);
        return area == "evidence" || area.starts_with("evidence/") || (area.empty() && fold(row.name) == "evidence");
    }

    std::string reclaim_budget_kind_of(const ReclaimListingRow& row)
    {
        if (reclaim_row_is_evidence(row))
        {
            return "evidence";
        }
        if (row.census_kind == "unmanifested")
        {
            return row.reclaim_class.empty() || row.reclaim_class == "none" ? std::string("unmanifested") : "unmanifested/" + row.reclaim_class;
        }
        return row.census_kind.empty() ? std::string("unknown") : row.census_kind;
    }

    ReclaimBudget build_reclaim_budget(const ReclaimListing& listing, std::uint64_t budget_bytes, const std::optional<FreeSpaceFloorStatus>& floor)
    {
        ReclaimBudget budget;
        budget.budget_bytes = budget_bytes;
        budget.floor = floor;
        std::uint64_t reclaim_now_bytes = 0;
        std::uint64_t would_reclaim_bytes = 0;
        for (std::size_t index = 0; index < listing.rows.size(); ++index)
        {
            const ReclaimListingRow& row = listing.rows[index];
            const std::string kind = reclaim_budget_kind_of(row);
            ReclaimBudgetKind& bucket = budget.by_kind[kind];
            add(bucket.used, row.bytes);
            if (kind == "evidence")
            {
                bucket.counted = false;
                add(budget.evidence, row.bytes);
                continue; // never counted, never a candidate
            }
            budget.used_bytes += row.bytes;
            if (row.action == ReclaimAction::Reclaim)
            {
                add(bucket.reclaim_now, row.bytes);
                reclaim_now_bytes += row.bytes;
            }
            if (!row.would_reclaim)
            {
                continue; // the reclaim decision does not allow it: never a budget candidate
            }
            add(bucket.would_reclaim, row.bytes);
            would_reclaim_bytes += row.bytes;
            ReclaimBudgetEviction eviction;
            eviction.row = index;
            eviction.tier = row.unmanifested ? ReclaimBudgetTier::Unmanifested
                : row.reclaim_class == reclaim_class_name(ReclaimClass::ExtraBuild) ? ReclaimBudgetTier::ExtraBuildLru
                                                                                     : ReclaimBudgetTier::ExpiredManifest;
            eviction.path = row.path;
            eviction.kind = kind;
            eviction.reclaim_class = row.reclaim_class;
            eviction.bytes = row.bytes;
            eviction.newest_mtime = row.newest_mtime;
            eviction.acts = row.action == ReclaimAction::Reclaim;
            budget.eviction.push_back(std::move(eviction));
        }
        // tier by tier; inside a tier the oldest newest-write first (longest idle / least recently used).
        std::stable_sort(budget.eviction.begin(), budget.eviction.end(), [](const ReclaimBudgetEviction& a, const ReclaimBudgetEviction& b) {
            if (a.tier != b.tier)
            {
                return static_cast<int>(a.tier) < static_cast<int>(b.tier);
            }
            if (a.newest_mtime != b.newest_mtime)
            {
                return a.newest_mtime < b.newest_mtime;
            }
            return folder_census_path_key(a.path) < folder_census_path_key(b.path);
        });

        budget.over_budget = budget_bytes > 0 && budget.used_bytes > budget_bytes;
        budget.over_budget_bytes = budget.over_budget ? budget.used_bytes - budget_bytes : 0;
        budget.below_floor = floor && floor->below;
        budget.floor_deficit_bytes = budget.below_floor ? floor->deficit_bytes : 0;
        budget.pressure = budget.over_budget || budget.below_floor;
        budget.needed_bytes = std::max(budget.over_budget_bytes, budget.floor_deficit_bytes);

        std::uint64_t cumulative = 0;
        for (ReclaimBudgetEviction& eviction : budget.eviction)
        {
            const bool needed_still = cumulative < budget.needed_bytes;
            cumulative += eviction.bytes;
            eviction.cumulative_bytes = cumulative;
            add(budget.candidates, eviction.bytes);
            if (needed_still)
            {
                eviction.selected = true;
                add(budget.selected, eviction.bytes);
                if (eviction.acts)
                {
                    add(budget.selected_acting, eviction.bytes);
                }
            }
        }
        budget.shortfall_bytes = budget.needed_bytes > budget.candidates.bytes ? budget.needed_bytes - budget.candidates.bytes : 0;
        budget.used_after_now = budget.used_bytes - std::min(budget.used_bytes, reclaim_now_bytes);
        budget.used_after_if_all_on = budget.used_bytes - std::min(budget.used_bytes, would_reclaim_bytes);
        budget.used_after_selected = budget.used_bytes - std::min(budget.used_bytes, budget.selected.bytes);
        return budget;
    }

    std::vector<std::string> format_reclaim_budget_log_lines(const ReclaimBudget& budget)
    {
        std::vector<std::string> lines;
        lines.push_back("reclaim-budget: used=" + std::to_string(budget.used_bytes) + " budget=" + std::to_string(budget.budget_bytes) +
            " over_budget=" + std::to_string(budget.over_budget_bytes) + " evidence_not_counted=" + std::to_string(budget.evidence.bytes) +
            " floor_deficit=" + std::to_string(budget.floor_deficit_bytes) + " pressure=" + (budget.pressure ? "true" : "false") +
            " needed=" + std::to_string(budget.needed_bytes) + " candidates=" + std::to_string(budget.candidates.entries) + "/" +
            std::to_string(budget.candidates.bytes) + " selected=" + std::to_string(budget.selected.entries) + "/" +
            std::to_string(budget.selected.bytes) + " selected_acting=" + std::to_string(budget.selected_acting.entries) + "/" +
            std::to_string(budget.selected_acting.bytes) + " shortfall=" + std::to_string(budget.shortfall_bytes) +
            " used_after_now=" + std::to_string(budget.used_after_now) + " used_after_if_all_on=" + std::to_string(budget.used_after_if_all_on));
        if (budget.floor)
        {
            lines.push_back("reclaim-budget " + format_free_space_floor_line(*budget.floor));
        }
        for (const auto& [kind, bucket] : budget.by_kind)
        {
            lines.push_back("reclaim-budget kind=" + kind + (bucket.counted ? "" : " (not counted)") + " entries=" +
                std::to_string(bucket.used.entries) + " bytes=" + std::to_string(bucket.used.bytes) + " would_reclaim=" +
                std::to_string(bucket.would_reclaim.bytes) + " reclaim_now=" + std::to_string(bucket.reclaim_now.bytes));
        }
        return lines;
    }

    nlohmann::json reclaim_budget_to_json(const ReclaimBudget& budget, std::size_t max_rows)
    {
        nlohmann::json kinds = nlohmann::json::object();
        for (const auto& [kind, bucket] : budget.by_kind)
        {
            kinds[kind] = nlohmann::json{{"used", bucket_json(bucket.used)},
                {"wouldReclaim", bucket_json(bucket.would_reclaim)},
                {"reclaimNow", bucket_json(bucket.reclaim_now)},
                {"counted", bucket.counted}};
        }
        nlohmann::json eviction = nlohmann::json::array();
        std::size_t omitted = 0;
        for (const ReclaimBudgetEviction& row : budget.eviction)
        {
            if (eviction.size() >= max_rows)
            {
                ++omitted;
                continue;
            }
            eviction.push_back(nlohmann::json{{"path", utf8_string(row.path)},
                {"tier", std::string(reclaim_budget_tier_name(row.tier))},
                {"kind", row.kind},
                {"class", row.reclaim_class},
                {"bytes", row.bytes},
                {"newestMtime", row.newest_mtime},
                {"acts", row.acts},
                {"selected", row.selected},
                {"cumulativeBytes", row.cumulative_bytes}});
        }
        nlohmann::json floor = nullptr;
        if (budget.floor)
        {
            nlohmann::json volumes = nlohmann::json::array();
            for (const FreeSpaceVolume& volume : budget.floor->volumes)
            {
                volumes.push_back(nlohmann::json{{"what", volume.what},
                    {"path", utf8_string(volume.path)},
                    {"available", volume.available ? nlohmann::json(*volume.available) : nlohmann::json(nullptr)},
                    {"below", volume.below}});
            }
            floor = nlohmann::json{{"floorBytes", budget.floor->floor_bytes},
                {"below", budget.floor->below},
                {"unknown", budget.floor->unknown},
                {"deficitBytes", budget.floor->deficit_bytes},
                {"volumes", volumes}};
        }
        return nlohmann::json{{"budgetBytes", budget.budget_bytes},
            {"usedBytes", budget.used_bytes},
            {"evidenceNotCounted", bucket_json(budget.evidence)},
            {"overBudget", budget.over_budget},
            {"overBudgetBytes", budget.over_budget_bytes},
            {"floor", floor},
            {"belowFloor", budget.below_floor},
            {"floorDeficitBytes", budget.floor_deficit_bytes},
            {"pressure", budget.pressure},
            {"neededBytes", budget.needed_bytes},
            {"byKind", kinds},
            {"candidates", bucket_json(budget.candidates)},
            {"selected", bucket_json(budget.selected)},
            {"selectedActing", bucket_json(budget.selected_acting)},
            {"shortfallBytes", budget.shortfall_bytes},
            {"usedAfterNow", budget.used_after_now},
            {"usedAfterIfAllOn", budget.used_after_if_all_on},
            {"usedAfterSelected", budget.used_after_selected},
            {"eviction", eviction},
            {"evictionOmitted", omitted}};
    }

    namespace
    {
        // Unlinks every reparse point under `dir` (never entering one). False + error on the first failure.
        [[nodiscard]] bool unlink_nested_links(const std::filesystem::path& dir, std::uint64_t& unlinked, std::string& error)
        {
            std::error_code ec;
            std::filesystem::directory_iterator it(dir, ec);
            if (ec)
            {
                error = "cannot list " + utf8_string(dir) + ": " + ec.message();
                return false;
            }
            std::vector<std::filesystem::path> subdirs;
            for (const std::filesystem::directory_iterator end; it != end;)
            {
                const std::filesystem::path child = it->path();
                if (is_reparse_point(child))
                {
                    std::error_code remove_ec;
                    std::filesystem::remove(child, remove_ec); // the link itself, never its target
                    if (remove_ec)
                    {
                        error = "cannot unlink " + utf8_string(child) + ": " + remove_ec.message();
                        return false;
                    }
                    ++unlinked;
                }
                else
                {
                    std::error_code status_ec;
                    const auto status = std::filesystem::symlink_status(child, status_ec);
                    if (!status_ec && std::filesystem::is_directory(status))
                    {
                        subdirs.push_back(child);
                    }
                }
                std::error_code inc_ec;
                it.increment(inc_ec);
                if (inc_ec)
                {
                    error = "listing " + utf8_string(dir) + " failed part-way: " + inc_ec.message();
                    return false;
                }
            }
            for (const auto& sub : subdirs)
            {
                if (!unlink_nested_links(sub, unlinked, error))
                {
                    return false;
                }
            }
            return true;
        }

        void push_line(ReclaimListing& listing, const ReclaimListingRow& row, std::string outcome, std::uint64_t bytes, std::string reason)
        {
            listing.removal.push_back(ReclaimRemovalLine{.path = row.path, .outcome = std::move(outcome), .bytes = bytes, .reason = std::move(reason)});
        }
    } // namespace

    ReclaimFolderRemoval remove_reclaim_folder(const std::filesystem::path& dir)
    {
        ReclaimFolderRemoval out;
        try
        {
            if (is_reparse_point(dir))
            {
                out.error = "the folder itself is a junction/symlink: never removed";
                return out;
            }
            if (!unlink_nested_links(dir, out.links_unlinked, out.error))
            {
                return out;
            }
            if (!remove_directory_with_retry(dir))
            {
                out.error = "remove_directory_with_retry could not remove it";
                return out;
            }
            std::error_code ec;
            out.removed = !std::filesystem::exists(dir, ec) && !ec;
            if (!out.removed)
            {
                out.error = "still present after the delete";
            }
        }
        catch (const std::exception& error)
        {
            out.removed = false;
            out.error = error.what();
        }
        return out;
    }

    void execute_reclaim_listing(ReclaimListing& listing, const ReclaimContext& context, const ReclaimRemovalHooks& hooks)
    {
        listing.removal_ran = true;
        const std::filesystem::path& build_root = context.roots.build_root;
        // Under pressure (over the budget or below the free-space floor) the switched-on rows go in
        // the budget's eviction order; otherwise in the listing's order (manifested first,
        // unmanifested last). The SET is the same either way: every row whose action is reclaim.
        std::vector<const ReclaimListingRow*> order;
        order.reserve(listing.rows.size());
        if (listing.budget && listing.budget->pressure)
        {
            std::vector<bool> taken(listing.rows.size(), false);
            for (const ReclaimBudgetEviction& eviction : listing.budget->eviction)
            {
                if (eviction.row < listing.rows.size() && !taken[eviction.row])
                {
                    taken[eviction.row] = true;
                    order.push_back(&listing.rows[eviction.row]);
                }
            }
            for (std::size_t index = 0; index < listing.rows.size(); ++index)
            {
                if (!taken[index])
                {
                    order.push_back(&listing.rows[index]);
                }
            }
        }
        else
        {
            for (const ReclaimListingRow& row : listing.rows)
            {
                order.push_back(&row);
            }
        }
        for (const ReclaimListingRow* row_pointer : order)
        {
            const ReclaimListingRow& row = *row_pointer;
            if (row.action != ReclaimAction::Reclaim)
            {
                continue; // keep rows never reach a delete
            }
            if (hooks.should_stop && hooks.should_stop())
            {
                push_line(listing, row, "refused", 0, "the daemon is stopping: left for the next tick");
                continue;
            }
            // ---- the path: strictly under the build root, no link anywhere, still there ----
            if (row.root != "build" || !strictly_under(build_root, row.path) || !resolves_under(build_root, row.path))
            {
                push_line(listing, row, "refused", 0, "not strictly under the build root (lexically and on disk): never touched");
                continue;
            }
            if (is_reparse_point(row.path))
            {
                push_line(listing, row, "refused", 0, "the folder itself is a junction/symlink: never removed");
                continue;
            }
            std::error_code exists_ec;
            if (!std::filesystem::exists(row.path, exists_ec) || exists_ec)
            {
                push_line(listing, row, "refused", 0, "gone since the listing (nothing to do)");
                continue;
            }
            // ---- fresh inputs, fresh decision ----
            std::optional<std::vector<SessionAgeRecord>> records = hooks.refresh_records ? hooks.refresh_records() : std::nullopt;
            if (!records)
            {
                push_line(listing, row, "refused", 0, "the session rows could not be re-read right before the delete (doubt = keep)");
                continue;
            }
            std::optional<ReclaimLiveSignals> live = hooks.refresh_live ? hooks.refresh_live() : std::nullopt;
            if (!live)
            {
                push_line(listing, row, "refused", 0, "the live signals could not be re-read right before the delete (doubt = keep)");
                continue;
            }
            FolderCensusEntry fresh = census_folder_entry("build", row.area, row.path);
            fresh.worktree = row.worktree_pairing;
            fresh.sibling_of = row.sibling_of;
            ReclaimContext recheck = context;
            recheck.records = std::move(*records);
            recheck.live = std::move(*live);
            if (hooks.now)
            {
                recheck.now = hooks.now();
            }
            const ReclaimInput input = build_reclaim_input(fresh, recheck);
            const ReclaimDecision decision = decide_reclaim(input);
            if (decision.action != ReclaimAction::Reclaim)
            {
                push_line(listing, row, "refused", 0,
                    "re-check right before the delete: " + std::string(reclaim_reason_name(decision.reason)) + ": " + decision.text);
                continue;
            }
            // ---- the delete ----
            const ReclaimFolderRemoval removal = hooks.remove ? hooks.remove(row.path) : remove_reclaim_folder(row.path);
            if (removal.removed)
            {
                add(listing.removed, fresh.bytes);
                push_line(listing, row, "removed", fresh.bytes,
                    std::string(reclaim_reason_name(decision.reason)) + ": " + decision.text +
                        (removal.links_unlinked > 0 ? " (" + std::to_string(removal.links_unlinked) + " link(s) unlinked first, targets untouched)"
                                                    : std::string()));
            }
            else
            {
                push_line(listing, row, "failed", 0, removal.error);
            }
        }
    }

    std::vector<std::string> format_reclaim_log_lines(const ReclaimListing& listing)
    {
        std::vector<std::string> lines;
        lines.push_back("reclaim-listing: census_at=" + (listing.census_at ? format_system_time_utc(*listing.census_at) : std::string("none")) +
            " entries=" + std::to_string(listing.total.entries) + " bytes=" + std::to_string(listing.total.bytes) +
            " reclaim_now=" + std::to_string(listing.reclaim_now.entries) + "/" + std::to_string(listing.reclaim_now.bytes) +
            " would_reclaim_if_all_on=" + std::to_string(listing.would_reclaim.entries) + "/" + std::to_string(listing.would_reclaim.bytes) +
            " switches: " + format_reclaim_switches(listing.switches));
        for (const auto& [reason, bucket] : listing.by_reason)
        {
            lines.push_back("reclaim-listing reason=" + reason + " entries=" + std::to_string(bucket.entries) + " bytes=" + std::to_string(bucket.bytes));
        }
        for (const auto& [reclaim_class, bucket] : listing.by_class)
        {
            lines.push_back("reclaim-listing would-reclaim class=" + reclaim_class + " entries=" + std::to_string(bucket.entries) +
                " bytes=" + std::to_string(bucket.bytes));
        }
        if (listing.budget)
        {
            for (std::string& line : format_reclaim_budget_log_lines(*listing.budget))
            {
                lines.push_back(std::move(line));
            }
        }
        if (listing.removal_ran)
        {
            lines.push_back("reclaim-removal: removed=" + std::to_string(listing.removed.entries) + " bytes=" +
                std::to_string(listing.removed.bytes) + " attempted=" + std::to_string(listing.removal.size()));
            for (const ReclaimRemovalLine& line : listing.removal)
            {
                lines.push_back("reclaim-removal " + line.outcome + " path=" + utf8_string(line.path) + " bytes=" + std::to_string(line.bytes) +
                    " -- " + line.reason);
            }
        }
        for (const ReclaimListingRow& row : listing.rows)
        {
            if (row.action != ReclaimAction::Reclaim && !row.would_reclaim)
            {
                continue;
            }
            lines.push_back(std::string("reclaim-listing ") + (row.action == ReclaimAction::Reclaim ? "reclaim" : "would-reclaim") +
                " path=" + utf8_string(row.path) + " kind=" + row.reclaim_class + " owner=" + row.owner + " bytes=" + std::to_string(row.bytes) +
                " reason=" + std::string(reclaim_reason_name(row.reason)) + " -- " + row.text);
        }
        return lines;
    }

    nlohmann::json reclaim_listing_to_json(const ReclaimListing& listing, std::size_t max_rows)
    {
        nlohmann::json switches = nlohmann::json::object();
        switches["job_temp"] = listing.switches.job_temp;
        switches["job_logs"] = listing.switches.job_logs;
        switches["test_scratch"] = listing.switches.test_scratch;
        switches["scratch"] = listing.switches.scratch;
        switches["extra_build"] = listing.switches.extra_build;
        switches["legacy"] = listing.switches.legacy;
        switches["unmanifested"] = listing.switches.unmanifested;

        const auto buckets = [](const std::map<std::string, ReclaimBucket>& map) {
            nlohmann::json out = nlohmann::json::object();
            for (const auto& [key, bucket] : map)
            {
                out[key] = bucket_json(bucket);
            }
            return out;
        };

        nlohmann::json rows = nlohmann::json::array();
        std::size_t omitted = 0;
        for (const ReclaimListingRow& row : listing.rows)
        {
            if (rows.size() >= max_rows)
            {
                ++omitted;
                continue;
            }
            rows.push_back(nlohmann::json{
                {"path", utf8_string(row.path)},
                {"root", row.root},
                {"area", row.area},
                {"name", row.name},
                {"kind", row.census_kind},
                {"class", row.reclaim_class},
                {"owner", row.owner},
                {"bytes", row.bytes},
                {"newestMtime", row.newest_mtime},
                {"action", std::string(reclaim_action_name(row.action))},
                {"reason", std::string(reclaim_reason_name(row.reason))},
                {"text", row.text},
                {"order", row.order_group},
                {"wouldReclaim", row.would_reclaim},
                {"unmanifested", row.unmanifested},
            });
        }

        nlohmann::json removal = nlohmann::json::array();
        for (const ReclaimRemovalLine& line : listing.removal)
        {
            removal.push_back(nlohmann::json{
                {"path", utf8_string(line.path)}, {"outcome", line.outcome}, {"bytes", line.bytes}, {"reason", line.reason}});
        }

        return nlohmann::json{
            {"schema", 1},
            {"at", iso_or_empty(listing.at)},
            {"censusAt", iso_or_empty(listing.census_at)},
            {"switches", switches},
            {"total", bucket_json(listing.total)},
            {"reclaimNow", bucket_json(listing.reclaim_now)},
            {"wouldReclaimIfAllOn", bucket_json(listing.would_reclaim)},
            {"byAction", buckets(listing.by_action)},
            {"byReason", buckets(listing.by_reason)},
            {"byClass", buckets(listing.by_class)},
            {"removalRan", listing.removal_ran},
            {"removed", bucket_json(listing.removed)},
            {"removal", removal},
            {"rows", rows},
            {"rowsOmitted", omitted},
            {"budget", listing.budget ? reclaim_budget_to_json(*listing.budget, max_rows) : nlohmann::json(nullptr)},
        };
    }
} // namespace kaarne::Orchestrator
