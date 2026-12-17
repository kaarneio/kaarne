// SPDX-License-Identifier: AGPL-3.0-or-later
// See ReclaimDecision.hpp.
// Pure: no clock, no disk, no database, no process table in this file.

#include "kaarne/Orchestrator/ReclaimDecision.hpp"

#include "kaarne/Orchestrator/FolderCensus.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>
#include <utility>

namespace kaarne::Orchestrator
{
    namespace
    {
        constexpr std::array<ReclaimReason, 20> kAllReasons{
            ReclaimReason::OutsideRoots,
            ReclaimReason::NotThisReaper,
            ReclaimReason::Evidence,
            ReclaimReason::KaarneMain,
            ReclaimReason::ProtectedSlug,
            ReclaimReason::LiveSession,
            ReclaimReason::ResumableWorktree,
            ReclaimReason::NoOwnerRow,
            ReclaimReason::Doubt,
            ReclaimReason::LiveProcessOrLock,
            ReclaimReason::KeepUntilNotReached,
            ReclaimReason::Young,
            ReclaimReason::WorktreeExists,
            ReclaimReason::UnmanifestedListed,
            ReclaimReason::SwitchOff,
            ReclaimReason::OwnerTerminalPastRetention,
            ReclaimReason::TestScratchPastCap,
            ReclaimReason::JobTempOrphan,
            ReclaimReason::JobLogsWorktreeGone,
            ReclaimReason::KeepUntilPassed,
        };

        constexpr std::array<ReclaimClass, 6> kAllClasses{
            ReclaimClass::ExtraBuild,
            ReclaimClass::TestScratch,
            ReclaimClass::JobLogs,
            ReclaimClass::JobTemp,
            ReclaimClass::Scratch,
            ReclaimClass::Legacy,
        };

        [[nodiscard]] std::string fold(std::string text)
        {
            return Platform::path_key_fold_ascii(std::move(text));
        }

        // "5.0 h" below three days, "12.3 d" above.
        [[nodiscard]] std::string format_age(std::chrono::seconds age)
        {
            const double hours = static_cast<double>(age.count()) / 3600.0;
            char buffer[48];
            if (hours < 72.0)
            {
                std::snprintf(buffer, sizeof(buffer), "%.1f h", hours);
            }
            else
            {
                std::snprintf(buffer, sizeof(buffer), "%.1f d", hours / 24.0);
            }
            return buffer;
        }

        [[nodiscard]] std::string format_hours(std::chrono::hours hours)
        {
            return hours.count() % 24 == 0 && hours.count() >= 48 ? std::to_string(hours.count() / 24) + " d"
                                                                   : std::to_string(hours.count()) + " h";
        }

        [[nodiscard]] ReclaimDecision keep(ReclaimReason reason, std::string text)
        {
            ReclaimDecision decision;
            decision.action = ReclaimAction::Keep;
            decision.reason = reason;
            decision.text = std::move(text);
            return decision;
        }

        [[nodiscard]] std::string switch_key(ReclaimClass reclaim_class)
        {
            std::string name(reclaim_class_name(reclaim_class));
            for (char& c : name)
            {
                if (c == '-')
                {
                    c = '_';
                }
            }
            return "reclaim_" + name + "_enabled";
        }

        [[nodiscard]] bool is_evidence(const ReclaimInput& input)
        {
            const std::string area = fold(input.area);
            if (input.census_kind == "evidence" || (input.manifest && input.manifest->kind == DirKind::Evidence))
            {
                return true;
            }
            if (input.root != "build")
            {
                return false;
            }
            return area == "evidence" || area.starts_with("evidence/") || (area.empty() && fold(input.name) == "evidence");
        }

        [[nodiscard]] bool is_kaarne_main(const ReclaimInput& input)
        {
            if (input.root != "build")
            {
                return false;
            }
            if (input.manifest && input.manifest->kind == DirKind::SessionBuild && input.manifest->label == "primary-checkout")
            {
                return true;
            }
            const std::string area = fold(input.area);
            return !area.empty() && area.find('/') == std::string::npos && fold(input.name) == area + "-main";
        }

        // Owner-session retention: Live / Doubt / NoRow keep; Terminal reclaims once BOTH the close and
        // the newest write are older than `retention`.
        [[nodiscard]] ReclaimDecision owner_rule(const ReclaimInput& input, std::string_view what, std::chrono::hours retention,
            std::chrono::seconds idle)
        {
            const ReclaimOwner& owner = input.owner;
            const std::string label(what);
            switch (owner.state)
            {
            case ReclaimOwnerState::Live:
                return keep(ReclaimReason::LiveSession, label + ": owner session is live (" + owner.detail + ")");
            case ReclaimOwnerState::Doubt:
                return keep(ReclaimReason::Doubt, label + ": owner session state is unclear (" + owner.detail + ")");
            case ReclaimOwnerState::NoRow:
            case ReclaimOwnerState::NotLooked:
                return keep(ReclaimReason::NoOwnerRow,
                    label + ": no session row owns it" + (owner.detail.empty() ? std::string() : " (" + owner.detail + ")") +
                        " -- listed only");
            case ReclaimOwnerState::Terminal:
                break;
            }
            if (!owner.terminal_at)
            {
                return keep(ReclaimReason::Doubt, label + ": owner session is terminal but has no close time");
            }
            const auto since_close = std::chrono::duration_cast<std::chrono::seconds>(input.now - *owner.terminal_at);
            if (since_close < retention)
            {
                return keep(ReclaimReason::Young, label + ": owner session " + owner.session_id + " closed " +
                        format_age(std::max(since_close, std::chrono::seconds{0})) + " ago (< " + format_hours(retention) + ")");
            }
            if (idle < retention)
            {
                return keep(ReclaimReason::Young, label + ": written " + format_age(idle) + " ago (< " + format_hours(retention) + ")");
            }
            ReclaimDecision decision;
            decision.action = ReclaimAction::Reclaim;
            decision.reason = ReclaimReason::OwnerTerminalPastRetention;
            decision.text = label + ": owner session " + owner.session_id + " closed " + format_age(since_close) + " ago, idle " +
                format_age(idle) + " (>= " + format_hours(retention) + ")";
            return decision;
        }

        [[nodiscard]] ReclaimDecision reclaim(ReclaimReason reason, std::string text)
        {
            ReclaimDecision decision;
            decision.action = ReclaimAction::Reclaim;
            decision.reason = reason;
            decision.text = std::move(text);
            return decision;
        }
    } // namespace

    std::string_view reclaim_action_name(ReclaimAction action) noexcept
    {
        return action == ReclaimAction::Reclaim ? "reclaim" : "keep";
    }

    std::string_view reclaim_reason_name(ReclaimReason reason) noexcept
    {
        switch (reason)
        {
        case ReclaimReason::OutsideRoots: return "outside-roots";
        case ReclaimReason::NotThisReaper: return "not-this-reaper";
        case ReclaimReason::Evidence: return "evidence";
        case ReclaimReason::KaarneMain: return "kaarne-main";
        case ReclaimReason::ProtectedSlug: return "protected-slug";
        case ReclaimReason::LiveSession: return "live-session";
        case ReclaimReason::ResumableWorktree: return "resumable-worktree";
        case ReclaimReason::NoOwnerRow: return "no-owner-row";
        case ReclaimReason::Doubt: return "doubt";
        case ReclaimReason::LiveProcessOrLock: return "live-process-or-lock";
        case ReclaimReason::KeepUntilNotReached: return "keep-until-not-reached";
        case ReclaimReason::Young: return "young";
        case ReclaimReason::WorktreeExists: return "worktree-exists";
        case ReclaimReason::UnmanifestedListed: return "unmanifested-listed";
        case ReclaimReason::SwitchOff: return "switch-off";
        case ReclaimReason::OwnerTerminalPastRetention: return "owner-terminal-past-retention";
        case ReclaimReason::TestScratchPastCap: return "test-scratch-past-cap";
        case ReclaimReason::JobTempOrphan: return "job-temp-orphan";
        case ReclaimReason::JobLogsWorktreeGone: return "job-logs-worktree-gone";
        case ReclaimReason::KeepUntilPassed: return "keep-until-passed";
        }
        return "doubt";
    }

    std::span<const ReclaimReason> all_reclaim_reasons() noexcept
    {
        return kAllReasons;
    }

    bool reclaim_reason_is_reclaim(ReclaimReason reason) noexcept
    {
        switch (reason)
        {
        case ReclaimReason::OwnerTerminalPastRetention:
        case ReclaimReason::TestScratchPastCap:
        case ReclaimReason::JobTempOrphan:
        case ReclaimReason::JobLogsWorktreeGone:
        case ReclaimReason::KeepUntilPassed:
            return true;
        default:
            return false;
        }
    }

    std::string_view reclaim_class_name(ReclaimClass reclaim_class) noexcept
    {
        switch (reclaim_class)
        {
        case ReclaimClass::None: return "none";
        case ReclaimClass::ExtraBuild: return "extra-build";
        case ReclaimClass::TestScratch: return "test-scratch";
        case ReclaimClass::JobLogs: return "job-logs";
        case ReclaimClass::JobTemp: return "job-temp";
        case ReclaimClass::Scratch: return "scratch";
        case ReclaimClass::Legacy: return "legacy";
        }
        return "none";
    }

    std::span<const ReclaimClass> all_reclaim_classes() noexcept
    {
        return kAllClasses;
    }

    bool ReclaimSwitches::on(ReclaimClass reclaim_class) const noexcept
    {
        switch (reclaim_class)
        {
        case ReclaimClass::ExtraBuild: return extra_build;
        case ReclaimClass::TestScratch: return test_scratch;
        case ReclaimClass::JobLogs: return job_logs;
        case ReclaimClass::JobTemp: return job_temp;
        case ReclaimClass::Scratch: return scratch;
        case ReclaimClass::Legacy: return legacy;
        case ReclaimClass::None: return false;
        }
        return false;
    }

    std::string_view reclaim_owner_state_name(ReclaimOwnerState state) noexcept
    {
        switch (state)
        {
        case ReclaimOwnerState::NotLooked: return "not-looked";
        case ReclaimOwnerState::NoRow: return "no-row";
        case ReclaimOwnerState::Live: return "live";
        case ReclaimOwnerState::Terminal: return "terminal";
        case ReclaimOwnerState::Doubt: return "doubt";
        }
        return "doubt";
    }

    ReclaimOwner resolve_reclaim_owner(
        const ReclaimOwnerQuery& query, const std::vector<SessionAgeRecord>& records, const std::function<bool(std::int64_t)>& pid_alive)
    {
        ReclaimOwner owner;
        const std::string dir_key = query.working_dir.empty() ? std::string() : folder_census_path_key(query.working_dir);
        if (query.session_id.empty() && dir_key.empty())
        {
            owner.state = ReclaimOwnerState::NoRow;
            owner.detail = "nothing names an owner";
            return owner;
        }

        bool any = false;
        bool doubt = false;
        std::string doubt_detail;
        std::optional<std::chrono::system_clock::time_point> newest_close;
        std::string newest_id;
        for (const auto& record : records)
        {
            const bool by_id = !query.session_id.empty() && record.session_id == query.session_id;
            const bool by_dir = !dir_key.empty() && !record.working_dir.empty() &&
                folder_census_path_key(path_from_utf8(record.working_dir)) == dir_key;
            if (!by_id && !by_dir)
            {
                continue;
            }
            any = true;
            if ((record.status == "running" || record.status == "exited" || record.status == "sleeping") && record.resumable)
            {
                owner.resumable = true;
            }
            if (reap_status_holds_worktree(record.status))
            {
                owner.state = ReclaimOwnerState::Live;
                owner.session_id = record.session_id;
                owner.detail = "session " + record.session_id + " is " + record.status;
                return owner; // a live row wins over everything
            }
            if (record.status != "exited" && record.status != "killed")
            {
                doubt = true;
                doubt_detail = "session " + record.session_id + " has status '" + record.status + "'";
                continue;
            }
            if (record.os_pid && *record.os_pid > 0 && pid_alive && pid_alive(*record.os_pid))
            {
                owner.state = ReclaimOwnerState::Live;
                owner.session_id = record.session_id;
                owner.detail = "session " + record.session_id + " is " + record.status + " but its process " +
                    std::to_string(*record.os_pid) + " is alive";
                return owner;
            }
            const std::string& close_text = record.closed_at.empty() ? record.updated_at : record.closed_at;
            const auto closed = parse_storage_utc_timestamp(close_text);
            if (!closed)
            {
                doubt = true;
                doubt_detail = "session " + record.session_id + " has no readable close time ('" + close_text + "')";
                continue;
            }
            if (!newest_close || *closed > *newest_close)
            {
                newest_close = closed;
                newest_id = record.session_id;
            }
        }
        if (!any)
        {
            owner.state = ReclaimOwnerState::NoRow;
            owner.detail = !query.session_id.empty() ? "no row for session " + query.session_id : "no row with that working dir";
            return owner;
        }
        if (doubt)
        {
            owner.state = ReclaimOwnerState::Doubt;
            owner.detail = doubt_detail;
            return owner;
        }
        owner.state = ReclaimOwnerState::Terminal;
        owner.session_id = newest_id;
        owner.terminal_at = newest_close;
        owner.detail = "session " + newest_id + " is terminal";
        return owner;
    }

    ReclaimClass reclaim_class_of(const ReclaimInput& input)
    {
        if (input.root != "build" || !input.directory || input.link)
        {
            return ReclaimClass::None;
        }
        if (input.manifest)
        {
            switch (input.manifest->kind)
            {
            case DirKind::ExtraBuild: return ReclaimClass::ExtraBuild;
            case DirKind::TestScratch: return ReclaimClass::TestScratch;
            case DirKind::JobLogs: return ReclaimClass::JobLogs;
            case DirKind::JobTemp: return ReclaimClass::JobTemp;
            case DirKind::Scratch: return ReclaimClass::Scratch;
            case DirKind::Legacy: return ReclaimClass::Legacy;
            case DirKind::SessionBuild:
            case DirKind::Evidence:
                return ReclaimClass::None;
            }
            return ReclaimClass::None;
        }
        // Unmanifested: the class its place implies.
        const std::string area = fold(input.area);
        if (area == "t")
        {
            return ReclaimClass::TestScratch;
        }
        if (area == "tmp")
        {
            // Only the daemon's own job-temp shape; anything else under tmp/ is not judged here.
            return fold(input.name).starts_with("bj_") ? ReclaimClass::JobTemp : ReclaimClass::None;
        }
        if (area.starts_with("jobs/") && area.find('/', 5) == std::string::npos)
        {
            return ReclaimClass::JobLogs;
        }
        if (area == "scratch")
        {
            return ReclaimClass::Scratch;
        }
        if (area == "extra-build")
        {
            return ReclaimClass::ExtraBuild;
        }
        if (input.worktree_pairing == "sibling" || input.worktree_pairing == "orphan")
        {
            return ReclaimClass::ExtraBuild;
        }
        return ReclaimClass::None; // paired session build dirs, top-level folders, anything else
    }

    ReclaimDecision decide_reclaim(const ReclaimInput& input)
    {
        const bool unmanifested = input.directory && !input.link && !input.manifest.has_value();
        const auto finish = [&](ReclaimDecision decision, ReclaimClass reclaim_class) {
            decision.reclaim_class = reclaim_class;
            decision.unmanifested = unmanifested;
            decision.order_group = unmanifested ? 1 : 0;
            return decision;
        };

        // ---- nothing outside the roots, no link, no loose file, no backup, never evidence ----
        if (!input.under_roots)
        {
            return finish(keep(ReclaimReason::OutsideRoots, "not strictly under a census root: never touched"), ReclaimClass::None);
        }
        if (input.link)
        {
            return finish(keep(ReclaimReason::NotThisReaper, "junction/symlink: never followed, never removed"), ReclaimClass::None);
        }
        if (!input.directory)
        {
            return finish(keep(ReclaimReason::NotThisReaper, "loose file: this reaper reclaims folders only"), ReclaimClass::None);
        }
        if (input.root == "backups" || input.census_kind == "db-backup")
        {
            return finish(keep(ReclaimReason::NotThisReaper, "database backup: the backup prune's, never this reaper's"), ReclaimClass::None);
        }
        if (is_evidence(input))
        {
            return finish(keep(ReclaimReason::Evidence, "evidence is never reclaimed"), ReclaimClass::None);
        }

        // ---- worktree checkouts: listed, never removed here ----
        if (input.root == "worktrees")
        {
            if (input.census_kind != "worktree")
            {
                return finish(keep(ReclaimReason::NotThisReaper, "folder under the worktrees root that is not a checkout: listed only"),
                    ReclaimClass::None);
            }
            if (input.protected_slug)
            {
                return finish(keep(ReclaimReason::ProtectedSlug, "worktree checkout of a protected slug (" + input.protected_detail + ")"),
                    ReclaimClass::None);
            }
            if (input.owner.state == ReclaimOwnerState::Live)
            {
                return finish(keep(ReclaimReason::LiveSession, "worktree checkout of a live session (" + input.owner.detail + ")"),
                    ReclaimClass::None);
            }
            if (input.owner.resumable)
            {
                return finish(keep(ReclaimReason::ResumableWorktree,
                                  "worktree checkout of a resumable session (" + input.owner.session_id +
                                      "): kept for Resume"),
                    ReclaimClass::None);
            }
            if (input.owner.state == ReclaimOwnerState::NoRow)
            {
                return finish(keep(ReclaimReason::NoOwnerRow,
                                  "worktree checkout with no session row: listed only; this reaper never removes a checkout or a branch"),
                    ReclaimClass::None);
            }
            return finish(keep(ReclaimReason::NotThisReaper,
                              "worktree checkout: the session-age reaper's domain; this reaper never removes a checkout or a branch"),
                ReclaimClass::None);
        }
        if (input.root != "build")
        {
            return finish(keep(ReclaimReason::NotThisReaper, "not under the build root: listed only"), ReclaimClass::None);
        }

        // ---- build root: shared outputs, the primary checkout, protected slugs ----
        const std::string name_key = fold(input.name);
        if (input.area.empty() && (name_key.starts_with(".") || name_key.starts_with("cargo-target-") || name_key == "desktop"))
        {
            return finish(keep(ReclaimReason::NotThisReaper, "daemon-owned shared output (dot-dir / cargo target / desktop): not this reaper's"),
                ReclaimClass::None);
        }
        if (is_kaarne_main(input))
        {
            return finish(keep(ReclaimReason::KaarneMain, "the primary checkout's build dir (<repo>-main): never reclaimed"),
                ReclaimClass::None);
        }
        if (input.protected_slug)
        {
            return finish(keep(ReclaimReason::ProtectedSlug,
                              "protected slug " + input.protected_detail + " (the owner's keep-list, is_hardcoded_protected_build_dir_slug)"),
                ReclaimClass::None);
        }

        const ReclaimClass reclaim_class = reclaim_class_of(input);
        if (reclaim_class == ReclaimClass::None)
        {
            if (input.manifest && input.manifest->kind == DirKind::SessionBuild)
            {
                return finish(keep(ReclaimReason::NotThisReaper,
                                  "session build dir: removed with its worktree by the existing reapers (reap_one_worktree, "
                                  "session-age pass, budget tick), not by this reaper"),
                    reclaim_class);
            }
            if (input.worktree_pairing == "paired")
            {
                return finish(keep(ReclaimReason::NotThisReaper,
                                  "build dir of an existing worktree: removed with its worktree by the existing reapers, not by this reaper"),
                    reclaim_class);
            }
            return finish(keep(ReclaimReason::NotThisReaper, "a folder this reaper has no class for (top-level or unknown place): listed only"),
                reclaim_class);
        }

        // ---- live signals, unreadable inputs ----
        if (input.live_reference)
        {
            return finish(keep(ReclaimReason::LiveProcessOrLock, "live: " + *input.live_reference), reclaim_class);
        }
        if (input.walk_errors > 0)
        {
            return finish(keep(ReclaimReason::Doubt, std::to_string(input.walk_errors) +
                                                         " entries could not be read while sizing: size and age are unreliable"),
                reclaim_class);
        }
        if (input.newest_mtime <= 0)
        {
            return finish(keep(ReclaimReason::Doubt, "no write time could be read"), reclaim_class);
        }
        if (input.manifest && !input.manifest->keep_until.empty())
        {
            const auto keep_until = parse_storage_utc_timestamp(input.manifest->keep_until);
            if (!keep_until)
            {
                return finish(keep(ReclaimReason::Doubt, "manifest keepUntil '" + input.manifest->keep_until + "' is unreadable"),
                    reclaim_class);
            }
            if (*keep_until > input.now)
            {
                return finish(keep(ReclaimReason::KeepUntilNotReached, "manifest keepUntil " + input.manifest->keep_until + " not reached yet"),
                    reclaim_class);
            }
        }

        const auto newest = std::chrono::system_clock::time_point{std::chrono::seconds{input.newest_mtime}};
        const std::chrono::seconds idle = std::max(std::chrono::seconds{0}, std::chrono::duration_cast<std::chrono::seconds>(input.now - newest));
        const ReclaimRetention& retention = input.retention;
        if (unmanifested && idle < retention.unmanifested_min_idle)
        {
            return finish(keep(ReclaimReason::Young, "unmanifested (" + input.unmanifested_reason + "): written " + format_age(idle) +
                                                         " ago (< " + format_hours(retention.unmanifested_min_idle) + " for a folder without a manifest)"),
                reclaim_class);
        }

        // ---- the class's own rule ----
        ReclaimDecision decision;
        const std::string what = std::string(reclaim_class_name(reclaim_class));
        switch (reclaim_class)
        {
        case ReclaimClass::JobTemp:
            decision = idle >= retention.job_temp_idle
                ? reclaim(ReclaimReason::JobTempOrphan, "job temp: no running job or gate owner names it, idle " + format_age(idle) +
                          " (>= " + format_hours(retention.job_temp_idle) + ")")
                : keep(ReclaimReason::Young, "job temp: written " + format_age(idle) + " ago (< " + format_hours(retention.job_temp_idle) + ")");
            break;
        case ReclaimClass::JobLogs:
            if (input.worktree_exists == ReclaimTristate::Yes)
            {
                decision = keep(ReclaimReason::WorktreeExists, "job logs of an existing worktree (the daemon keeps the newest 20)");
            }
            else if (input.worktree_exists == ReclaimTristate::Unknown)
            {
                decision = keep(ReclaimReason::Doubt, "job logs: whether their worktree still exists is unknown");
            }
            else
            {
                decision = idle >= retention.job_logs_idle
                    ? reclaim(ReclaimReason::JobLogsWorktreeGone, "job logs whose worktree is gone, idle " + format_age(idle) + " (>= " +
                              format_hours(retention.job_logs_idle) + ")")
                    : keep(ReclaimReason::Young, "job logs whose worktree is gone, written " + format_age(idle) + " ago (< " +
                              format_hours(retention.job_logs_idle) + ")");
            }
            break;
        case ReclaimClass::Legacy:
            if (!input.manifest || input.manifest->keep_until.empty())
            {
                decision = keep(ReclaimReason::Doubt, "adopted legacy folder without a keepUntil: no rule reclaims it");
            }
            else
            {
                decision = idle >= retention.legacy_idle
                    ? reclaim(ReclaimReason::KeepUntilPassed, "adopted legacy folder past its keepUntil " + input.manifest->keep_until +
                              ", idle " + format_age(idle))
                    : keep(ReclaimReason::Young, "adopted legacy folder past its keepUntil, written " + format_age(idle) + " ago (< " +
                              format_hours(retention.legacy_idle) + ")");
            }
            break;
        case ReclaimClass::TestScratch:
            if (idle >= retention.test_scratch_cap)
            {
                decision = reclaim(ReclaimReason::TestScratchPastCap, "test scratch untouched for " + format_age(idle) + " (>= the " +
                        format_hours(retention.test_scratch_cap) + " hard cap, whatever the owner state)");
            }
            else
            {
                decision = owner_rule(input, what, retention.test_scratch, idle);
            }
            break;
        case ReclaimClass::ExtraBuild:
            decision = owner_rule(input, what, retention.extra_build, idle);
            break;
        case ReclaimClass::Scratch:
            decision = owner_rule(input, what, retention.scratch, idle);
            break;
        case ReclaimClass::None:
            decision = keep(ReclaimReason::Doubt, "no class");
            break;
        }

        if (decision.action != ReclaimAction::Reclaim)
        {
            return finish(std::move(decision), reclaim_class);
        }
        if (unmanifested)
        {
            decision.text = "unmanifested (" + input.unmanifested_reason + "); " + decision.text + "; reclaimed last";
        }

        // ---- the switches (all off by default; the user turns kinds on) ----
        decision.would_reclaim = true;
        if (unmanifested && !input.switches.unmanifested)
        {
            decision.action = ReclaimAction::Keep;
            decision.text = "would reclaim (" + std::string(reclaim_reason_name(decision.reason)) + "): " + decision.text +
                " -- reclaim_unmanifested_enabled is off";
            decision.reason = ReclaimReason::UnmanifestedListed;
            return finish(std::move(decision), reclaim_class);
        }
        if (!input.switches.on(reclaim_class))
        {
            decision.action = ReclaimAction::Keep;
            decision.text = "would reclaim (" + std::string(reclaim_reason_name(decision.reason)) + "): " + decision.text + " -- " +
                switch_key(reclaim_class) + " is off";
            decision.reason = ReclaimReason::SwitchOff;
            return finish(std::move(decision), reclaim_class);
        }
        return finish(std::move(decision), reclaim_class);
    }
} // namespace kaarne::Orchestrator
