// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The
// daemon's reclaim pass around the pure decide_reclaim (ReclaimDecision.hpp):
//
//   1. GATHER   build_reclaim_input: one census entry (FolderCensus.hpp) + the session rows (joined by
//               session id or working_dir), the live signals of this tick (active build jobs, the gate
//               lock owner, process command lines), the builder locks, the protected slugs and the
//               switches -> a ReclaimInput.
//   2. LIST     build_reclaim_listing: decide_reclaim for EVERY census entry -> one row each (path, kind,
//               owner, size, action, reason) with totals per action, reason and class, "reclaims now"
//               vs "would reclaim if every switch were on". Written to the log and to census.json
//               (`reclaim`) on every tick, whether or not anything is switched on.
//   3. REMOVE   execute_reclaim_listing (added with the removal wiring): only rows whose action is
//               reclaim (= their kind's switch is on), each re-verified right before the delete.
//
// Read-only except step 3. Never deletes a branch, never touches a path outside the census roots.

#include "kaarne/Orchestrator/FolderCensus.hpp"
#include "kaarne/Orchestrator/FreeSpaceFloor.hpp"
#include "kaarne/Orchestrator/ReclaimDecision.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace kaarne::Orchestrator
{
    // The switches in force now (RootsConfig resolve_reclaim_switch, every kind default off).
    [[nodiscard]] ReclaimSwitches resolve_reclaim_switches();
    // "job_temp=off job_logs=off ... unmanifested=off"
    [[nodiscard]] std::string format_reclaim_switches(const ReclaimSwitches& switches);

    // What is running right now, read once per tick.
    struct ReclaimLiveSignals
    {
        std::vector<std::pair<std::string, std::string>> active_jobs; // (job id, status): queued | running | orphaned-alive
        bool active_jobs_known = false;  // false = the job rows could not be read: every job-temp folder is doubt
        bool gate_present = false;       // build_root()/.gate-lock exists
        std::string gate_owner_text;     // its owner.txt, case-folded ("" when unreadable)
        // (pid, case-folded "image command line" with '/' separators) of every process whose command line
        // could be read.
        std::vector<std::pair<long long, std::string>> processes;
        bool processes_known = false;    // false = no process snapshot: every candidate is doubt
    };

    // Reads the gate lock owner text and the process table (Platform::snapshot_processes). `active_jobs`
    // comes from the caller's database (load_active_build_jobs); nullopt = could not be read.
    [[nodiscard]] ReclaimLiveSignals gather_reclaim_live_signals(
        const std::filesystem::path& build_root, std::optional<std::vector<std::pair<std::string, std::string>>> active_jobs);

    struct ReclaimContext
    {
        FolderCensusRoots roots;
        std::vector<SessionAgeRecord> records;
        ReclaimLiveSignals live;
        ReclaimSwitches switches;
        ReclaimRetention retention;
        std::chrono::system_clock::time_point now{};
        // Seams (empty = the real probe): an exited/killed row's pid is alive; a directory exists
        // (Yes/No, Unknown on an error); a builder lock inside a folder is held (its description).
        std::function<bool(std::int64_t)> pid_alive;
        std::function<ReclaimTristate(const std::filesystem::path&)> dir_exists;
        std::function<std::optional<std::string>(const std::filesystem::path&)> lock_held;
    };

    // Step 1. Never throws.
    [[nodiscard]] ReclaimInput build_reclaim_input(const FolderCensusEntry& entry, const ReclaimContext& context);

    // The protected slug `leaf` is, or is a `-<suffix>` sibling of; nullopt when none
    // (is_hardcoded_protected_build_dir_slug on the leaf and on every '-'-prefix of it).
    [[nodiscard]] std::optional<std::string> protected_slug_of(const std::string& leaf);

    struct ReclaimListingRow
    {
        std::string root;
        std::string area;
        std::string name;
        std::filesystem::path path;
        std::string census_kind;
        std::string worktree_pairing; // the census pairing (paired | sibling | orphan | ""), kept for the re-check
        std::string sibling_of;
        std::string reclaim_class; // reclaim_class_name
        std::string owner;         // short owner text ("-" when none)
        std::uint64_t bytes = 0;
        std::int64_t newest_mtime = 0;
        ReclaimAction action = ReclaimAction::Keep;
        ReclaimReason reason = ReclaimReason::Doubt;
        std::string text;
        int order_group = 0;
        bool would_reclaim = false;
        bool unmanifested = false;
    };

    struct ReclaimBucket
    {
        std::uint64_t entries = 0;
        std::uint64_t bytes = 0;
    };

    struct ReclaimRemovalLine
    {
        std::filesystem::path path;
        std::string outcome; // removed | refused | failed
        std::uint64_t bytes = 0;
        std::string reason;
    };

    // ---- BUDGET + FREE-SPACE FLOOR ----------------
    //
    // The budget counts EVERY census entry except evidence (shown, never counted), per kind, against
    // reclaim_budget_bytes, and the free-space floor (FreeSpaceFloor.hpp) adds the volume's deficit. Its
    // eviction list is ONLY the rows decide_reclaim already marks would_reclaim -- never a live, young,
    // resumable, protected, evidence, main-checkout folder, a checkout or a branch -- in this order:
    //   tier 1 expired-manifest  manifested rows (not extra builds) whose own rule ran out, oldest write first
    //   tier 2 unmanifested      folders without a manifest, longest idle first
    //   tier 3 extra-build-lru   manifested extra builds, least recently written first
    // A row ACTS (is deleted) only when its action is reclaim, i.e. its kind's switch is on: with
    // every switch off the budget lists and deletes nothing.

    enum class ReclaimBudgetTier
    {
        ExpiredManifest = 1,
        Unmanifested = 2,
        ExtraBuildLru = 3,
    };

    [[nodiscard]] std::string_view reclaim_budget_tier_name(ReclaimBudgetTier tier) noexcept;

    struct ReclaimBudgetKind
    {
        ReclaimBucket used;          // every entry of this kind
        ReclaimBucket would_reclaim; // the rules say reclaim (every switch on)
        ReclaimBucket reclaim_now;   // switch on: removed by this tick
        bool counted = true;         // false for evidence
    };

    struct ReclaimBudgetEviction
    {
        std::size_t row = 0;         // index into ReclaimListing::rows
        ReclaimBudgetTier tier = ReclaimBudgetTier::ExpiredManifest;
        std::filesystem::path path;
        std::string kind;            // budget kind (reclaim_budget_kind_of)
        std::string reclaim_class;
        std::uint64_t bytes = 0;
        std::int64_t newest_mtime = 0;
        bool acts = false;           // the row's action is reclaim (its switch is on)
        bool selected = false;       // part of the prefix that covers needed_bytes
        std::uint64_t cumulative_bytes = 0; // bytes of this row and every row before it
    };

    struct ReclaimBudget
    {
        std::uint64_t budget_bytes = 0;     // 0 = the budget is off
        std::uint64_t used_bytes = 0;       // every counted kind
        ReclaimBucket evidence;             // shown, never counted, never reclaimed
        std::uint64_t over_budget_bytes = 0;
        std::optional<FreeSpaceFloorStatus> floor;
        std::uint64_t floor_deficit_bytes = 0;
        bool over_budget = false;
        bool below_floor = false;
        bool pressure = false;              // over budget or below the floor
        std::uint64_t needed_bytes = 0;     // max(over budget, floor deficit)
        std::map<std::string, ReclaimBudgetKind> by_kind;
        std::vector<ReclaimBudgetEviction> eviction; // every would_reclaim row, in eviction order
        ReclaimBucket candidates;           // every eviction row
        ReclaimBucket selected;             // the prefix covering needed_bytes
        ReclaimBucket selected_acting;      // selected AND switch on
        std::uint64_t shortfall_bytes = 0;  // needed_bytes the candidates cannot cover
        std::uint64_t used_after_now = 0;            // used - every switched-on reclaim row
        std::uint64_t used_after_if_all_on = 0;      // used - every would_reclaim row
        std::uint64_t used_after_selected = 0;       // used - the selected prefix
    };

    // The budget kind of a listing row: the census kind; an unmanifested folder is split by its reclaim class
    // ("unmanifested/test-scratch", ...; "unmanifested" when it has none). "evidence" for evidence.
    [[nodiscard]] std::string reclaim_budget_kind_of(const ReclaimListingRow& row);
    [[nodiscard]] bool reclaim_row_is_evidence(const ReclaimListingRow& row);

    struct ReclaimListing;

    // Pure over the listing (its rows, actions and would_reclaim flags), the budget and a floor reading.
    [[nodiscard]] ReclaimBudget build_reclaim_budget(
        const ReclaimListing& listing, std::uint64_t budget_bytes, const std::optional<FreeSpaceFloorStatus>& floor);

    [[nodiscard]] std::vector<std::string> format_reclaim_budget_log_lines(const ReclaimBudget& budget);
    // census.json `reclaim.budget`; `max_rows` bounds `eviction`.
    [[nodiscard]] nlohmann::json reclaim_budget_to_json(
        const ReclaimBudget& budget, std::size_t max_rows = std::numeric_limits<std::size_t>::max());

    struct ReclaimListing
    {
        std::optional<std::chrono::system_clock::time_point> at;
        std::optional<std::chrono::system_clock::time_point> census_at;
        ReclaimSwitches switches;
        // Rows in removal order: action reclaim first (manifested, then unmanifested; oldest write first),
        // then would-reclaim (same order), then every keep row.
        std::vector<ReclaimListingRow> rows;
        ReclaimBucket total;
        ReclaimBucket reclaim_now;   // action == reclaim (switch on)
        ReclaimBucket would_reclaim; // would_reclaim (every switch on)
        std::map<std::string, ReclaimBucket> by_action;
        std::map<std::string, ReclaimBucket> by_reason;
        std::map<std::string, ReclaimBucket> by_class; // classes of would-reclaim rows only
        // The budget and free-space floor over this listing (build_reclaim_budget); nullopt when
        // the caller computed none. Under pressure the removal walks budget->eviction.
        std::optional<ReclaimBudget> budget;
        // Filled by the removal step; empty on a listing-only tick.
        bool removal_ran = false;
        std::vector<ReclaimRemovalLine> removal;
        ReclaimBucket removed;
    };

    // Step 2. Pure over the census and the context (the probes in the context aside).
    [[nodiscard]] ReclaimListing build_reclaim_listing(const FolderCensus& census, const ReclaimContext& context);

    // ---- step 3: removal --------------------------------------------------------------------------

    struct ReclaimFolderRemoval
    {
        bool removed = false;
        std::uint64_t links_unlinked = 0; // junctions/symlinks inside, unlinked (the link only) before the delete
        std::string error;
    };

    // Junction-safe removal of ONE folder: refuses a folder that is itself a reparse point; walks the tree
    // WITHOUT entering any reparse point and unlinks every junction/symlink found (std::filesystem::remove
    // on the link: the target is never touched; any failure stops before anything else is deleted); then
    // remove_directory_with_retry on the folder, which then holds no link to follow. Never throws.
    [[nodiscard]] ReclaimFolderRemoval remove_reclaim_folder(const std::filesystem::path& dir);

    struct ReclaimRemovalHooks
    {
        // Re-read right before EACH delete (TOCTOU: a session resumed, a job started, a process opened it
        // after the listing). Empty or nullopt = the delete is refused.
        std::function<std::optional<std::vector<SessionAgeRecord>>()> refresh_records;
        std::function<std::optional<ReclaimLiveSignals>()> refresh_live;
        std::function<std::chrono::system_clock::time_point()> now; // empty = the context's `now`
        std::function<bool()> should_stop;                          // true = stop before the next row
        // empty = remove_reclaim_folder (a test seam; production never sets it)
        std::function<ReclaimFolderRemoval(const std::filesystem::path&)> remove;
    };

    // Step 3. For every row whose action is reclaim (= its kind's switch, and for an unmanifested folder
    // reclaim_unmanifested_enabled, is on), in listing order (manifested first, unmanifested last):
    //   * the path must be strictly under the BUILD root, lexically and resolved on disk (no link in a
    //     parent), must not itself be a link, and must still exist;
    //   * the session rows and the live signals are re-read, the folder is re-read from disk (manifest,
    //     size, newest write -- census_folder_entry) and decide_reclaim runs again on those fresh
    //     inputs: anything but reclaim refuses the delete, with that reason;
    //   * then remove_reclaim_folder.
    // Fills listing.removal (one line per attempted row: removed | refused | failed), listing.removed and
    // removal_ran. Never touches a worktree checkout, never runs git, never deletes a branch.
    void execute_reclaim_listing(ReclaimListing& listing, const ReclaimContext& context, const ReclaimRemovalHooks& hooks);

    // The log lines of a listing: one summary line, one line per reason and per class, then one line per
    // row whose action is reclaim or that would be reclaimed with every switch on (path kind owner size
    // action reason). The full listing (every keep row too) is census.json `reclaim.rows`.
    [[nodiscard]] std::vector<std::string> format_reclaim_log_lines(const ReclaimListing& listing);

    // census.json `reclaim` (and GET /api/worktrees `reclaim`, with `max_rows` bounding `rows`;
    // `rowsOmitted` counts what was left out). Additive: no schema step.
    [[nodiscard]] nlohmann::json reclaim_listing_to_json(
        const ReclaimListing& listing, std::size_t max_rows = std::numeric_limits<std::size_t>::max());
} // namespace kaarne::Orchestrator
