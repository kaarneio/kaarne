// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Superseded memories are auto-cleared after a configurable retention period
// (weeks) of non-surfacing on results. Before this, a memory was never
// deleted (MemoryStore.hpp remember()'s comment); this file holds the ONE path
// that deletes a memory row, and it only ever takes superseded ones.
//
// THE RULE (all timestamps "YYYY-MM-DD HH:MM:SS" UTC text, computed in C++ and
// bound, compared as text -- that format sorts chronologically). With the
// retention D days and `now`, cutoff C = now - D. A memory is purged when ALL
// hold:
//   1. it is superseded (memory.superseded_by set) -- a current memory is never
//      touched, whatever its age;
//   2. the row itself is old: created_at <= C (a NULL created_at counts as old;
//      rule 3 still guards it);
//   3. it has been superseded for D days: memory_retention.superseded_at <= C.
//      A superseded memory with no superseded_at yet (superseded by a path that
//      does not stamp, or before v115 backfilled it) is STAMPED by a real pass
//      (its clock starts then) and is not purged in that pass;
//   4. it has not surfaced for D days: every memory_served.served_at
//      (digest/recall) <= C and memory_retention.last_got_at (an exact-id read,
//      record_memory_access) <= C -- or never;
//   5. no memory that stays has superseded_by = it (memory.superseded_by is a
//      real FK): a superseded memory still pointed at by a predecessor that is
//      kept is kept too (computed to a fixpoint, and again after the batch cut).
// D = 0 means keep forever: nothing is read, stamped or purged.
//
// THE PURGE, per memory, inside one transaction for the batch: a
// memory_tombstone row {id, kind, title, superseded_by, visibility, author_id,
// workspace_id, repo_id, created_at, pruned_at}; then its memory_link rows, its
// search entry (SearchIndex::delete_memory), its embedding rows, its
// memory_served rows, its memory_retention row, and the memory row. Members of
// the batch are deleted referers-first (a predecessor before the memory it
// points at), so the self FK holds at every statement; members of a
// superseded_by cycle are kept. work_link rows naming a purged id are left as
// they are: the id resolves to its tombstone (find_memory_tombstone /
// resolve_memory_successor). export_memories is unchanged -- a superseded
// memory is exported in full until the pass that purges it, and the periodic
// sweep runs right after a backup that holds it (PeriodicBackup.hpp).
namespace kaarne::Storage
{
    inline constexpr int kDefaultSupersededRetentionDays = 28;

    // At most this many memories are purged by one pass -- one bounded write
    // transaction; the rest go on the next pass.
    inline constexpr std::size_t kSupersededPruneBatchLimit = 500;

    // "YYYY-MM-DD HH:MM:SS" for the current UTC second (the same text form
    // SQLite's datetime('now') writes, so it compares with existing columns).
    [[nodiscard]] std::string retention_utc_now();

    // `stamp` minus `days` whole days, same text form. Error when `stamp` is
    // not "YYYY-MM-DD HH:MM:SS".
    [[nodiscard]] std::expected<std::string, Error> retention_cutoff(std::string_view stamp, int days);

    struct SupersededPruneOptions
    {
        int retention_days = kDefaultSupersededRetentionDays; // 0 = keep forever; negative is refused
        bool dry_run = true;                                  // true: read only -- no stamp, no purge
        std::string now;                                      // empty = retention_utc_now(); tests pin it
        std::size_t batch_limit = kSupersededPruneBatchLimit;
        // Test seam: a real pass calls it after its purge
        // statements and before its commit, with the write transaction still
        // open. Empty in production.
        std::function<void()> before_commit;
    };

    struct SupersededPruneCandidate
    {
        std::string memory_id;
        std::string kind;
        std::string title;
        std::string superseded_by;
        std::string created_at;      // empty = NULL
        std::string superseded_at;   // empty = not stamped yet
        std::string last_surfaced_at; // max(served_at, last_got_at); empty = never
    };

    struct SupersededPruneReport
    {
        int retention_days = 0;
        bool disabled = false; // retention_days == 0: nothing was looked at
        bool dry_run = true;
        std::string now;
        std::string cutoff;
        std::size_t superseded_total = 0;   // superseded memories seen
        std::size_t stamped = 0;            // unstamped ones whose clock this pass started (0 on a dry run)
        std::size_t unstamped = 0;          // unstamped ones (a dry run reports them here, a real pass stamps them)
        std::size_t kept_young = 0;         // rule 2 or 3 failed
        std::size_t kept_surfaced = 0;      // rule 4 failed
        std::size_t kept_referenced = 0;    // rule 5 failed (incl. cycles)
        std::size_t deferred = 0;           // eligible, left for the next pass by batch_limit
        std::vector<SupersededPruneCandidate> pruned; // purged -- or, on a dry run, what WOULD be purged
    };

    // One pass of the rule above. A dry run is read-only. A real pass runs in
    // its own transaction (the caller must not hold one).
    [[nodiscard]] std::expected<SupersededPruneReport, Error> prune_superseded_memories(
        Database& db, const SupersededPruneOptions& options);

    // One log line: "memory-retention pruned=N ..." / "would-prune=N ..." /
    // "memory-retention disabled ...".
    [[nodiscard]] std::string format_superseded_prune_summary(const SupersededPruneReport& report);

    // Starts (or keeps) the retention clock of a memory that was just
    // superseded: memory_retention.superseded_at = `stamp` (upsert). Called by
    // remember()/update_memory() inside their own transaction.
    [[nodiscard]] std::expected<void, Error> stamp_memory_superseded(
        Database& db, std::string_view memory_id, std::string_view stamp);

    // Rule 4's exact-id read: memory_retention.last_got_at = `stamp` (default
    // now) for each id that names an existing memory; unknown ids are skipped.
    // One transaction. Called by memory(action="get") for the live memory it
    // returns (Mcp/Tools/ToolsMemory.cpp handle_memory_get_tool).
    // That get reads the row BEFORE this stamp runs, so a purge
    // can commit in between. An id with no memory row but a memory_tombstone
    // lost that race and is an ERROR (nothing is stamped), never a skip, so the
    // get fails instead of returning a row that is gone. The stamp and the
    // purge are both write transactions, so one of two orders holds: the
    // stamp commits first, and the purge's own in-transaction read keeps the
    // memory (rule 4); or the purge commits first, and this refuses.
    [[nodiscard]] std::expected<void, Error> record_memory_access(
        Database& db, const std::vector<std::string>& memory_ids, std::string_view stamp = {});

    struct MemoryTombstone
    {
        std::string memory_id;
        std::string kind;
        std::string title;
        std::string superseded_by; // empty = none recorded
        std::string visibility;
        std::optional<std::int64_t> author_id;
        std::optional<std::int64_t> workspace_id;
        std::optional<std::int64_t> repo_id;
        std::string created_at;
        std::string pruned_at;
    };

    // The tombstone of a purged memory, nullopt when `memory_id` was never
    // purged. No visibility filtering here -- a caller that shows it to a
    // principal applies the memory visibility rule to visibility/author_id.
    [[nodiscard]] std::expected<std::optional<MemoryTombstone>, Error> find_memory_tombstone(
        Database& db, std::string_view memory_id);

    // The memory visibility rule (MemoryStore.cpp get_memory_overview) applied
    // to a tombstone: nullopt (the operator) sees everything, a principal sees
    // 'workspace' tombstones and its own 'private' ones.
    [[nodiscard]] bool memory_tombstone_visible(const MemoryTombstone& tombstone, std::optional<std::int64_t> viewer_principal_id);

    // Ids of the tombstones whose memory_id starts with `prefix` and that
    // `viewer_principal_id` may see (same rule as above), sorted. Used by the
    // memory tool's 8-char short-id expansion, so an id quoted before its
    // memory was purged still resolves.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_memory_tombstone_ids_with_prefix(
        Database& db, std::string_view prefix, std::optional<std::int64_t> viewer_principal_id);

    // Follows superseded_by from `memory_id` through live rows and tombstones
    // to the first live, current memory (at most 32 hops). nullopt when the
    // chain ends in a tombstone with no successor, loops, or `memory_id` is
    // unknown.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_memory_successor(
        Database& db, std::string_view memory_id);

    // Drops the tombstone of `memory_id` (import_memories re-creating a purged
    // memory: an id is a row OR a tombstone, never both). No row is not an error.
    [[nodiscard]] std::expected<void, Error> forget_memory_tombstone(Database& db, std::string_view memory_id);
} // namespace kaarne::Storage
