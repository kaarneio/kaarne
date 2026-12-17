// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The reap thread's run log, table reap_run (schema v108).
//
// One row per reap RUN of the dashboard's reap thread (Server::run_periodic_
// worktree_reap): begin_reap_run writes it 'running' when the run starts (the
// settings in force are snapshotted on the row), finish_reap_run completes it
// with the counts the reapers returned when it ends. A row a dead daemon left
// 'running' is closed 'interrupted' by close_interrupted_reap_runs on the next
// boot. Retention: prune_reap_runs keeps the newest kReapRunRetention rows.
//
// Readers: GET /api/instance/reap-runs (the Settings "Reaping" card's Runs
// section) and the notifications feed's derived 'reap' item (one item per
// run, id "reap-run-<id>", dismissable -> dismiss_reap_run).
//
// Writers go through the WriteQueue (Mcp::WriteQueueReapRunSink); this store
// itself is connection-agnostic, like every other Storage store.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // The newest rows kept by prune_reap_runs (finish_reap_run's caller prunes
    // after every completed run).
    inline constexpr int kReapRunRetention = 200;

    // The settings in force when the run started.
    struct ReapRunSettings
    {
        int worktree_after_hours = 0; // session_reap_after_hours
        int build_after_hours = 0;    // build_reap_after_hours
        double interval_hours = 0.0;  // reap_run_interval_hours (the armed interval)
    };

    // What a run did, summed over its passes.
    struct ReapRunCounts
    {
        int worktrees_reaped = 0;    // session-age reaped + sweep worktrees_removed
        int worktrees_held = 0;      // session-age candidates skipped (dirty checkout, refused re-check, ...)
        int worktrees_young = 0;     // session-age: finished less than worktree_after_hours ago
        int build_dirs_reaped = 0;   // sweep build_dirs_deleted + budget evictions + build dirs removed with a reaped worktree
        int build_dirs_skipped = 0;  // budget eviction candidates the re-check refused
        int scratch_dirs_reaped = 0; // quick-chat scratch dirs
        std::uint64_t bytes_freed = 0;
        int errors = 0;
    };

    struct ReapRunRow
    {
        std::int64_t id = 0;
        std::string kind;    // the passes of the run, '+'-joined: "quick_chat+session_age+sweep"
        std::string trigger; // "scheduled" | "manual"
        std::string status;  // "running" | "ok" | "error" | "interrupted"
        std::string started_at;
        std::string ended_at; // empty while running
        std::optional<std::int64_t> duration_ms;
        ReapRunSettings settings;
        ReapRunCounts counts;
        std::string error_text;   // empty = none
        std::string dismissed_at; // empty = not dismissed
    };

    // Inserts a 'running' row (started_at = now) and returns its id. Refuses an
    // empty kind or a trigger other than scheduled|manual.
    [[nodiscard]] std::expected<std::int64_t, Error> begin_reap_run(
        Database& db, std::string_view kind, std::string_view trigger, const ReapRunSettings& settings);

    // Completes a run: ended_at = now, status ok|error|interrupted, the counts,
    // duration and error text (empty = NULL). Refuses status 'running'. An
    // unknown id is an Error.
    [[nodiscard]] std::expected<void, Error> finish_reap_run(
        Database& db, std::int64_t id, std::string_view status, const ReapRunCounts& counts, std::int64_t duration_ms,
        std::string_view error_text);

    // Newest first (id DESC), at most `limit` rows (clamped to 1..1000).
    // include_dismissed=false drops dismissed rows; since_utc (a
    // "YYYY-MM-DD HH:MM:SS" stamp) keeps only rows started at or after it.
    [[nodiscard]] std::expected<std::vector<ReapRunRow>, Error> list_reap_runs(
        Database& db, int limit, bool include_dismissed = true, std::optional<std::string> since_utc = std::nullopt);

    // Marks a run dismissed (the feed stops showing it). false = no such run;
    // dismissing twice is not an error (true, the first stamp kept).
    [[nodiscard]] std::expected<bool, Error> dismiss_reap_run(Database& db, std::int64_t id);

    // Boot recovery: every row still 'running' becomes 'interrupted' (ended_at
    // = now). Returns how many rows it closed.
    [[nodiscard]] std::expected<int, Error> close_interrupted_reap_runs(Database& db);

    // Keeps the newest `keep` rows (by id), deletes the rest. Returns how many
    // rows it deleted. keep < 1 is treated as 1.
    [[nodiscard]] std::expected<int, Error> prune_reap_runs(Database& db, int keep = kReapRunRetention);

    // A run that ENDED having reaped nothing
    // (no worktree, build dir or scratch dir) with 0 errors ends SILENTLY -- its
    // feed item stays (a compact line), but it never pops a notice, never opens
    // the rail and never counts as unread. Every start, and every end that
    // reaped something or errored, is announced.
    [[nodiscard]] bool reap_run_is_silent(const ReapRunRow& row);

    // The notice wording, shared by the feed item and the tests (the web layer
    // has a twin, web/ui/reapNotices.js reapNoticeText):
    //   running      "Reap run started — worktrees ≥24 h, builds ≥24 h"
    //   ok | error   "Reap run finished — 3 worktrees, 2 build dirs reaped, 1 held; 0 errors"
    //   interrupted  "Reap run interrupted — 1 worktree, 0 build dirs reaped, 0 held; 0 errors"
    //   silent       "Reap run finished — nothing reaped" (+ ", 1 held"), the compact line
    [[nodiscard]] std::string reap_run_notice_text(const ReapRunRow& row);
} // namespace kaarne::Storage
