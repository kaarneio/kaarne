// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The one-time migration of the folders that exist TODAY without a manifest: `kaarne --adopt-build-folders`
// walks the folder census (FolderCensus.hpp), applies the stage 1 rules to every entry and, only with
// --confirm, writes a `.kaarne-dir.json` (madeBy "adopted") into each folder that qualifies.
//
//   PLAN    build_adopt_plan: one row per census entry -- ADOPT (what would be written) or SKIP (why not).
//           The rules, first that applies decides:
//             outside the roots / a link (never followed) / a loose file / a checkout / a backup  skip
//             evidence (never)                                                                      skip
//             already manifested; a manifest FILE the reader cannot use (never overwritten)         skip
//             the daemon's shared outputs (dot-dirs, cargo-target-*, desktop)                       skip
//             the primary checkout's build dir (<slot>-main), a protected slug                      skip
//             no kind in the name table (provenance.md): listed only                                skip
//             live: the owner session runs, a build lock is held, a job / the gate / a process
//                   names the folder (the same signals as the reclaim pass, ReclaimTick.hpp)        skip
//             doubt: unreadable entries while sizing, no write time, an owner row that cannot be read
//             young: written within ReclaimRetention::unmanifested_min_idle                         skip
//             otherwise                                                                             ADOPT
//   KIND    from the place (the name table): t/* test-scratch, tmp/bj_* job-temp, jobs/<repo>/<leaf>
//           job-logs, scratch/* scratch, extra-build/* extra-build; in a repo slot a build dir that
//           pairs with a worktree is session-build, a `<worktree>-<suffix>` sibling is extra-build and
//           an orphan (an agent's hand-made folder) is legacy.
//   OWNER   joined by working_dir, never by the folder's name: a paired build dir and
//           a sibling belong to the worktree under the worktrees root, job logs to the worktree whose
//           leaf they are named for; the row's session id is recorded when a session row owns it.
//   KEEP    keepUntil = newest write + the kind's retention (ReclaimRetention -- no number is
//           repeated here); session-build has no retention in the table, so it carries none.
//   APPLY   apply_adopt_plan: only for ADOPT rows, and only with the caller's --confirm. Each row is
//           re-read from disk and re-decided on fresh session rows and live signals right before its
//           write; the manifest goes through write_dir_manifest_if_absent (temp file + no-replace
//           rename) into a folder whose manifest file does not exist. A failed write is reported for
//           that folder and the run goes on.
//
// This module deletes nothing, overwrites nothing, never enters a reparse point and never writes outside
// the build root. The plan accounts for every census entry and every top-level child of the roots: the
// unexplained remainder is zero or the plan says what it is.

#include "kaarne/Orchestrator/DirManifest.hpp"
#include "kaarne/Orchestrator/FolderCensus.hpp"
#include "kaarne/Orchestrator/ReclaimDecision.hpp"
#include "kaarne/Orchestrator/ReclaimTick.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    enum class AdoptAction
    {
        Adopt,
        Skip,
    };

    [[nodiscard]] std::string_view adopt_action_name(AdoptAction action) noexcept; // "adopt" | "skip"

    enum class AdoptReason
    {
        // ---- adopt ----
        Adopt, // "adopt"
        // ---- skip ----
        OutsideRoots,      // "outside-roots"
        Link,              // "link": a junction/symlink is never followed or written through
        LooseFile,         // "loose-file"
        NotBuildFolder,    // "not-a-build-folder": a checkout under the worktrees root, a database backup
        Evidence,          // "evidence": never
        AlreadyManifested, // "already-manifested"
        ManifestUnusable,  // "manifest-unusable": a .kaarne-dir.json is there but the reader cannot use it; never overwritten
        SharedOutput,      // "shared-output": dot-dir, cargo target, desktop output
        KaarneMain,         // "kaarne-main": the primary checkout's build dir
        ProtectedSlug,     // "protected-slug"
        NoKind,            // "no-kind": nothing in the name table says what this is
        Live,              // "live": a running session, a held lock, a running job, the gate owner or a process
        Doubt,             // "doubt": an input could not be read
        Young,             // "young": written too recently to adopt
    };

    [[nodiscard]] std::string_view adopt_reason_name(AdoptReason reason) noexcept;
    [[nodiscard]] std::span<const AdoptReason> all_adopt_reasons() noexcept;

    // The retention a kind is adopted with (keepUntil = newest write + this); nullopt = the kind has none
    // (session-build, evidence). Reads the numbers from `retention`, owns none.
    [[nodiscard]] std::optional<std::chrono::seconds> adopt_retention_for(DirKind kind, const ReclaimRetention& retention) noexcept;

    struct AdoptRow
    {
        FolderCensusEntry entry; // the census entry as walked (path, area, pairing, size, newest write)
        AdoptAction action = AdoptAction::Skip;
        AdoptReason reason = AdoptReason::Doubt;
        std::string text;                           // the printed reason / what would be written
        std::optional<DirKind> kind;                // the kind an ADOPT row is written with
        std::string owner_session_id;               // the session row the working_dir join found ("" = none)
        std::filesystem::path owner_working_dir;    // the join key recorded in the manifest ("" = none)
        std::string repo;
        std::string label;
        std::optional<std::chrono::system_clock::time_point> keep_until;
    };

    struct AdoptBucket
    {
        std::uint64_t entries = 0;
        std::uint64_t bytes = 0;
    };

    // The proof that the rows account for the root: the entries add up to the census' own total and every
    // top-level child of the root is an entry, the head of an area the entries come from, or an empty folder.
    struct AdoptRootAccount
    {
        std::string root;
        std::filesystem::path path;
        bool present = false;
        std::uint64_t entries = 0;
        std::uint64_t bytes = 0;
        std::uint64_t census_bytes = 0;            // FolderCensusRootTotal::total.bytes
        std::uint64_t top_level_children = 0;
        std::uint64_t explained_children = 0;
        std::vector<std::string> unexplained;      // top-level names no entry accounts for
    };

    struct AdoptPlan
    {
        std::optional<std::chrono::system_clock::time_point> at;
        std::optional<std::chrono::system_clock::time_point> census_at;
        std::vector<AdoptRow> rows;                // census order
        AdoptBucket total;
        AdoptBucket adopt;
        AdoptBucket skip;
        std::map<std::string, AdoptBucket> by_reason;   // adopt_reason_name -> bucket (every row)
        std::map<std::string, AdoptBucket> by_kind;     // DirKind name -> bucket (ADOPT rows only)
        std::vector<AdoptRootAccount> accounts;
        std::uint64_t unexplained_entries = 0;     // census entries with no row (never, by construction)
        std::uint64_t unexplained_bytes = 0;       // census total bytes - the rows' bytes
        std::uint64_t unexplained_children = 0;    // sum of accounts[].unexplained.size()

        [[nodiscard]] bool remainder_is_zero() const noexcept
        {
            return unexplained_entries == 0 && unexplained_bytes == 0 && unexplained_children == 0;
        }
    };

    // The decision for ONE census entry on the context's session rows and live signals (the reclaim pass's
    // ReclaimContext: roots, records, live, retention, now and the pid / dir / lock seams; the switches are
    // not read). Never throws.
    [[nodiscard]] AdoptRow decide_adopt(const FolderCensusEntry& entry, const ReclaimContext& context);

    // Pure over the census and the context (the probes in the context aside). Reads the root folders'
    // top-level names for the accounting; writes nothing.
    [[nodiscard]] AdoptPlan build_adopt_plan(const FolderCensus& census, const ReclaimContext& context);

    // The manifest an ADOPT row writes (madeBy adopted). keep_for is relative to `now`, whole seconds.
    [[nodiscard]] DirManifestSpec adopt_manifest_spec(const AdoptRow& row, std::chrono::system_clock::time_point now);

    struct AdoptWriteLine
    {
        std::filesystem::path path;
        std::string outcome; // written | refused | failed | stopped
        std::string text;
    };

    struct AdoptResult
    {
        std::vector<AdoptWriteLine> lines; // one per ADOPT row attempted, in plan order
        AdoptBucket written;
        std::uint64_t refused = 0;
        std::uint64_t failed = 0;
        std::uint64_t stopped = 0;
    };

    struct AdoptHooks
    {
        // Re-read before each write (TOCTOU: a session resumed, a job started, a process opened the folder
        // after the plan). Empty or nullopt = the plan's own inputs are used for that row.
        std::function<std::optional<std::vector<SessionAgeRecord>>()> refresh_records;
        std::function<std::optional<ReclaimLiveSignals>()> refresh_live;
        // The two refreshes run at most this often (a process snapshot is slow); 0 = before every write.
        std::chrono::milliseconds refresh_every{5000};
        std::function<std::chrono::system_clock::time_point()> now; // empty = the context's `now`
        std::function<bool()> should_stop;                          // true = stop before the next row
        // empty = write_dir_manifest_if_absent (a test seam; production never sets it)
        std::function<DirManifestWrite(const std::filesystem::path&, const DirManifestSpec&, std::chrono::system_clock::time_point)> write;
    };

    // Writes the manifests of the plan's ADOPT rows (the caller's --confirm is the only way here). Every row
    // is re-checked first: the path strictly under the build root and no link in any parent, the folder not
    // itself a link, then re-read from disk (census_folder_entry) and re-decided; anything but ADOPT refuses
    // that row with the fresh reason. Never throws.
    [[nodiscard]] AdoptResult apply_adopt_plan(const AdoptPlan& plan, const ReclaimContext& context, const AdoptHooks& hooks);

    // The printed plan: one line per row (verdict, place, kind, owner, size, newest write, keepUntil, what or
    // why), then the totals and the accounting. `dry_run` only changes the closing line.
    [[nodiscard]] std::vector<std::string> format_adopt_plan(const AdoptPlan& plan, bool dry_run);
    // The lines of the write pass: one per attempted row, then the totals.
    [[nodiscard]] std::vector<std::string> format_adopt_result(const AdoptResult& result);
} // namespace kaarne::Orchestrator
