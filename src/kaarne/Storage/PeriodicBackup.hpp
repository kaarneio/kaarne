// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Platform/Environment.hpp" // EnvNameCase, the child env allow-list mechanism

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    class Database;

    // Automatic backup: the counterpart of the one-off manual
    // `kaarne --backup` snapshot (AdminCli.cpp's backup_database,
    // VACUUM INTO + a memory-export JSON). Runs for as long as kaarned is up, on its own
    // thread, no operator action required, self-pruning. See Mcp/Server.hpp
    // (backup_thread_) for how it's wired into the server's own lifecycle.
    //
    // Deliberately NOT built on top of AdminCli.cpp's backup_database:
    // that function runs VACUUM INTO against the caller's own already-open
    // Database — fine for the offline `--backup` CLI (nothing else is ever
    // using that connection), wrong here, because Mcp::Server serializes
    // every use of its live db_ connection behind dispatch_mutex_ (see that
    // member's comment in Server.hpp) — running VACUUM INTO under that lock
    // would stall every in-flight MCP tool call and HTTP route for the
    // whole copy, which is the one thing this feature is required not to
    // do. Instead, online_backup below opens a BRAND NEW connection onto
    // the database file and drives SQLite's Online Backup API
    // (sqlite3_backup_init/step/finish) — entirely independent of db_ and
    // dispatch_mutex_, so it never contends with request handling. Multiple
    // independent connections to one WAL-mode database file are an
    // ordinary, supported SQLite configuration; this is the same mechanism
    // Python's sqlite3.Connection.backup() wraps.

    // Interval between automatic backups. An hour is a deliberately
    // conservative default for a database that's shown it can be actively,
    // destructively rewritten by a running background job — frequent
    // enough that a bad command mid-session loses at most a working hour,
    // not five days, while still cheap for an online-backup pass against a
    // dogfood-sized database. Named here (not a literal buried in the loop)
    // specifically so it's easy to find and change; there is no env var/CLI
    // surface for it yet — see PeriodicBackup.cpp's run_periodic_backup for
    // why that's a deliberately deferred follow-up, not an oversight.
    inline constexpr std::chrono::seconds kBackupInterval = std::chrono::hours(1);

    // How many recent backups to keep before older ones are pruned. 24 at
    // the hourly default above is "a full day of hourly snapshots" — enough
    // to recover from damage noticed hours after the fact, without the
    // backups/ directory growing without bound on a server that stays up
    // for weeks. Same "state the choice, don't bury it" reasoning as
    // kBackupInterval.
    inline constexpr int kBackupRetentionCount = 24;

    // Drives SQLite's Online Backup API against a NEW connection opened
    // onto `source_db_path` (never an existing/shared connection — see this
    // header's own top comment for why) into a fresh database file at
    // `destination_path`. Copies in ONE sqlite3_backup_step(-1) call
    // (not in 100-page chunks — see the
    // BackupCopyStats comment below for why), retrying briefly on SQLITE_BUSY/
    // SQLITE_LOCKED (a writer transiently holding a conflicting lock, not a
    // real failure) — see the .cpp for the exact chunk size and retry
    // delay. Safe to call against a database that's actively being written
    // to by another connection (WAL mode; that's the whole point).
    //
    // The BUSY/LOCKED retry loop is bounded (see the .cpp's
    // kBackupRetryCeiling) rather than spinning forever against a
    // persistent lock holder, AND checks `stop_token` between retries so a
    // shutdown request cuts it short immediately rather than only being
    // noticed on the next backup cycle — same reasoning as
    // run_periodic_backup's own wait loop below. `stop_token` defaults to a
    // fresh, non-stoppable token so existing callers (tests, any future
    // one-off caller with no shutdown concept of its own) are unaffected.
    //
    // `on_step`, when set, is
    // called after EVERY sqlite3_backup_step that copied pages (returned
    // SQLITE_OK or SQLITE_DONE) — never on a BUSY/LOCKED retry, which is
    // not progress — with sqlite3_backup_remaining/pagecount as read right
    // after that step. run_periodic_backup ticks its ProgressTripwire slot
    // from it, so a multi-hour copy of a multi-GB database that keeps
    // completing steps is never mistaken for a hang. `remaining` rising between two calls means
    // SQLite restarted the copy because another connection wrote the
    // source. Empty by default — existing callers are unaffected.
    using BackupStepCallback = std::function<void(int remaining, int page_count)>;

    // This SUPERSEDES the "small page chunks" and per-step-tick wording above.
    // SQLite restarts an online backup from page 1 whenever the source is
    // written through ANOTHER connection between two sqlite3_backup_step
    // calls; the 100-page loop, against a busy live daemon, restarted the
    // copy on nearly every commit. online_backup
    // now copies in ONE sqlite3_backup_step(-1) on its dedicated source
    // connection: one read transaction for the whole copy, so it cannot
    // restart, and the .bak is the database as it stood when the copy
    // began. In WAL mode writers are not blocked by that reader; the WAL
    // cannot be checkpointed past its snapshot until the copy ends.
    // Accepted trade-offs: `stop_token`
    // is honoured before the step and between BUSY/LOCKED retries only, so
    // a shutdown during a copy waits for that copy to finish; `on_step`
    // fires once, when the copy is done, so the tripwire slot is not
    // ticked during it (the hang watchdog's limit is max(3 x interval, its
    // threshold) — hours — far above one copy).
    //
    // What one online_backup did, filled in on success AND failure (the
    // periodic job logs it either way).
    struct BackupCopyStats
    {
        long long steps = 0;    // steps that copied pages (Progress/Done), not BUSY retries — 1 for a finished copy
        long long restarts = 0; // steps after which `remaining` did not go DOWN (SQLite restarted from page 1) — 0 by construction
        int page_count = 0;     // source pages, as of the last step
        bool stopped = false;   // the stop_token ended it before the copy, or while retrying BUSY/LOCKED
        // Filled by run_backup_cycle only:
        std::string integrity = "not-run"; // the new copy's integrity_check: "ok" | "failed" | "not-run"
        int pruned = 0;                    // older copies deleted after the new one passed
        // pre-migration copies the same cycle pruned down to the newest
        // kPreMigrationBackupKeep (prune_pre_migration_backups).
        int pruned_pre_migration = 0;
    };

    [[nodiscard]] std::expected<void, Error> online_backup(
        std::string_view source_db_path, std::string_view destination_path, std::stop_token stop_token = {},
        const BackupStepCallback& on_step = {}, BackupCopyStats* stats = nullptr);

    // The ONE name test for a Kaarne-made copy, used
    // by prune_backups and list_backup_copies (and by nothing looser): exactly
    // "kaarne.db.backup-" + 8 digits + "-" + 6 digits + ".bak", the name
    // run_backup_cycle writes (ordered by the stamp). The backup dir is user-chosen, so a lookalike
    // ("kaarne.db.backup-manual.bak") must never be listed, count toward `keep`
    // or be deleted -- with the old prefix+suffix test it sorted as the
    // newest copy and pushed a real one out.
    [[nodiscard]] bool is_backup_copy_file_name(std::string_view file_name);

    // Exactly is_backup_copy_file_name + ".partial", the name a copy has
    // while run_backup_cycle writes it. is_backup_copy_file_name REFUSES it, so prune_backups and list_backup_copies
    // never count, list, stat or delete a live .partial; run_backup_cycle alone removes leftovers (see there).
    [[nodiscard]] bool is_backup_partial_file_name(std::string_view file_name);

    // Deletes the oldest "kaarne.db.backup-*.bak" files directly under
    // `backup_dir` (only names is_backup_copy_file_name accepts), keeping the
    // `retention_count` most recent. Filenames
    // sort chronologically (the timestamp component is zero-padded
    // "YYYYMMDD-HHMMSS"), so a plain lexicographic sort orders oldest-first
    // without needing to stat or parse anything. `retention_count <= 0`
    // means "keep everything" — an inert default rather than a
    // misconfiguration that silently deletes every backup. A missing
    // `backup_dir` is not an error (nothing to prune yet). Best-effort per
    // file: one delete failing doesn't fail the whole call — pruning exists
    // to bound growth, not to guarantee exactly N files remain.
    // `pruned_out`, when given, receives how many files were deleted.
    [[nodiscard]] std::expected<void, Error> prune_backups(
        const std::filesystem::path& backup_dir, int retention_count, int* pruned_out = nullptr);

    // The copy taken BEFORE a schema migration runs,
    // by every opener that would migrate (Server::create, the admin CLI,
    // kaarne-index), so rolling back to the previous binary always has a copy it
    // can open. Otherwise only the manual `kaarne --backup` of docs/install.md
    // 8.2 and the periodic copy (up to an interval old) stand behind a migration.
    //
    // Runs only on a SQLite file at 0 < version < kSchemaVersion; returns the
    // copy, or nullopt when nothing was needed. Postgres has no built-in copy: it
    // logs that and goes on (storage.backup.command is the route there).
    //
    // <dir>/kaarne.db.pre-migration-v<from>-to-v<to>.bak: a name
    // is_backup_copy_file_name refuses, so the periodic `keep` never counts or
    // prunes it. It appears only after the copy passed integrity_check and still
    // reads <from>. Refuses (returns the Error, and the caller does not migrate)
    // when the copy fails: the database is untouched and the old binary still
    // opens it. KAARNE_SKIP_PRE_MIGRATION_BACKUP=1 skips the copy at the caller's
    // own risk, the same shape as KAARNE_ALLOW_NEWER_SCHEMA.
    //
    // One copy at a time across processes: an EXCLUSIVE lock on a side SQLite
    // file, which the OS drops if the holder dies, so a crash leaves no stale
    // claim. A process that waited re-checks and finds the copy already made. The
    // lock is held until this returns; the migration itself is not under it.
    //
    // Keeps the kPreMigrationBackupKeep newest copies (one database copy per
    // upgrade otherwise grows without bound), and only ever deletes names of
    // exactly this shape, plus a dead copy's leftover .tmp after a day.
    // The newest ONE
    // is kept (was 2), and the periodic backup cycle prunes them too
    // (prune_pre_migration_backups after every verified periodic copy), so the
    // copies of past upgrades no longer pile up beside the database.
    //
    // `backup_dir` is called only when a copy is really due, so a current database
    // never pays for resolving the setting.
    inline constexpr int kPreMigrationBackupKeep = 1;

    // Deletes every "kaarne.db.pre-migration-v<from>-to-v<to>.bak" directly under
    // `dir` but the kPreMigrationBackupKeep newest (highest target version, then
    // highest source), and a dead copy's leftover
    // "kaarne.db.pre-migration-v<from>-to-v<to>.bak.<n>.tmp" older than a day. Never
    // any other name (a lookalike such as "kaarne.db.pre-migration-manual.bak"
    // stays), never a fresh .tmp (a copy that may be in progress). Best-effort:
    // returns how many files it removed; a missing `dir` removes nothing.
    int prune_pre_migration_backups(const std::filesystem::path& dir);
    //
    // Free-space precheck: before the copy, the
    // backup dir's available space (std::filesystem::space) must cover
    // pre_migration_required_bytes(database file + its -wal file); the -shm file is not
    // copied by the online backup, so it is not counted. Too little refuses exactly like a
    // failed copy (the Error, no .tmp, the database untouched, the caller does not migrate)
    // with "pre-migration backup needs N.N GB free in <dir>, only M.M GB available ...".
    // A space query that errors (or a database file whose size cannot be read) is "unknown":
    // one warning in the server log and the copy goes ahead.
    inline constexpr int kPreMigrationMarginPercent = 10;
    inline constexpr std::uintmax_t kPreMigrationMarginMinBytes = 64ULL * 1024 * 1024;
    // size + max(size * 10%, 64 MiB), saturating.
    [[nodiscard]] std::uintmax_t pre_migration_required_bytes(std::uintmax_t database_and_wal_bytes);
    // The one WARN line a Postgres backend gets in place of a copy.
    [[nodiscard]] std::string pre_migration_postgres_warning(std::string_view step);

    // Test seams; an empty member means the real thing.
    struct PreMigrationBackupSeams
    {
        // Bytes available to this process in `dir`; the error_code is "unknown".
        std::function<std::expected<std::uintmax_t, std::error_code>(const std::filesystem::path& dir)> available_bytes;
        // Where this function's own log lines go (default: the server log).
        std::function<void(std::string_view line)> log;
    };

    [[nodiscard]] std::expected<std::optional<std::filesystem::path>, Error> backup_before_migration(
        Database& db, std::string_view database_path, const std::function<std::filesystem::path()>& backup_dir,
        const PreMigrationBackupSeams& seams = {});

    // One full backup cycle, used by both the periodic job and its test:
    // online_backup into `backup_dir`/kaarne.db.backup-<timestamp>.bak, then
    // prune_backups down to `retention_count`. `timestamp` is supplied by
    // the caller rather than computed in here — same testability reasoning
    // as AdminCli.cpp's backup_database (a test wants a deterministic,
    // collision-free filename, not "whatever second this ran in"). On a
    // failed online_backup, removes whatever partial destination file
    // sqlite3_open_v2's CREATE flag may already have left behind — a failed
    // backup must not leave something that looks like a real, restorable
    // snapshot. Returns the path written.
    //
    // `stop_token` (default a fresh non-stoppable token —
    // existing callers, e.g. backup_test.cpp, are unaffected) is threaded
    // straight through to online_backup's own retry loop; see that
    // function's comment.
    //
    // `on_step` is threaded straight through to
    // online_backup — see that function's comment.
    //
    // `stats` is threaded straight through to online_backup.
    //
    // Between the copy and the prune, the new
    // copy must pass check_backup_integrity. A copy that fails it is removed
    // and NOTHING is pruned (the older, good copies stay); the result is an
    // Error naming integrity_check. A shutdown requested after the copy but
    // before the check skips the check and the prune (stats->integrity stays
    // "not-run") -- an unverified copy never costs a verified one (see below
    // for what happens to the unverified file).
    //
    // The copy is written as
    // kaarne.db.backup-<timestamp>.bak.partial and renamed to its .bak name only
    // AFTER integrity_check passed, so a copy in progress is never listed, counted,
    // pruned or stat'ed (its closing fsync of a multi-GB file stalls any open/stat
    // for seconds), and the Settings card's newest-copy never names an unfinished
    // file. A shutdown between the copy and the check REMOVES the unverified
    // .partial (it never had a copy name), returns an Error and sets stats->stopped
    // -- the earlier "kept unverified" return is gone. CRASH RULE: a .partial (and
    // its -journal/-wal/-shm) left by a dead process is removed when the next cycle
    // starts, best-effort; a partial another process is writing is left alone on
    // Windows, where SQLite's open refuses the delete (no FILE_SHARE_DELETE).
    [[nodiscard]] std::expected<std::filesystem::path, Error> run_backup_cycle(
        std::string_view source_db_path, const std::filesystem::path& backup_dir, std::string_view timestamp, int retention_count,
        std::stop_token stop_token = {}, const BackupStepCallback& on_step = {}, BackupCopyStats* stats = nullptr);

    // "only if the DB changed."
    //
    // REJECTED approach, recorded so nobody re-tries it: PRAGMA
    // data_version (SQLite's own per-file change counter) looked like the
    // principled cross-process signal, but a genuinely fresh connection's
    // FIRST read of it does NOT reliably reflect the latest committed
    // state. A connection already open and read from
    // BEFORE a write correctly sees the bump on its next query; a
    // brand-new connection opened AFTER the write — even after its own
    // prior real SELECT against a live table — kept reporting the
    // pre-write value. Since online_backup deliberately opens a fresh,
    // uncached connection every cycle (this header's own top comment: db_
    // must never contend with dispatch_mutex_-guarded request handling),
    // "brand new connection" is exactly the shape this check needs to work
    // in, which data_version does not reliably support.
    //
    // Uses the source database file's own mtime instead — the max of
    // kaarne.db and kaarne.db-wal (WAL mode appends new commits to the -wal
    // file; it may not touch the main file's mtime at all until the next
    // checkpoint, so checking only the main file would miss recent writes
    // still sitting in the WAL). Coarse (filesystem timestamp resolution,
    // not a byte-exact change counter) but reliable for this
    // hourly, "did anything change at all" use, unlike the alternative
    // above.
    [[nodiscard]] std::expected<std::filesystem::file_time_type, Error> get_last_write_time(std::string_view db_path);

    // No TRUNCATE
    // checkpoint code ships here, only this: a once-per-hour observation
    // logged from the same process/thread that already owns the hourly
    // backup tick (dashboard-only, single owner), so a real WAL
    // growth trend would show up in server.log long before it became a
    // problem worth a code change.
    //
    // wal_bytes is a plain stat of `source_db_path`-wal (no PRAGMA needed
    // to read a file size) — 0 if the file doesn't exist (nothing written
    // since the last checkpoint, not an error). The checkpoint_* fields
    // come from `PRAGMA wal_checkpoint(PASSIVE)`'s three result columns,
    // read from a FRESH connection (same "never the caller's own" reasoning
    // as online_backup above): checkpoint_busy is 1 if another connection's
    // lock blocked this checkpoint from completing (0 otherwise),
    // checkpoint_log_frames is the WAL's total frame count at the time of
    // the call, checkpoint_checkpointed_frames is how many of those this
    // PASSIVE pass actually moved into the main file. PASSIVE never blocks
    // or excludes other connections (SQLite's own documented contract) —
    // unlike the TRUNCATE mode, deliberately not shipped
    // speculatively, this is a safe read, not a lock holder in its own
    // right.
    struct WalStatus
    {
        std::uintmax_t wal_bytes = 0;
        std::int64_t checkpoint_busy = 0;
        std::int64_t checkpoint_log_frames = 0;
        std::int64_t checkpoint_checkpointed_frames = 0;
    };
    [[nodiscard]] std::expected<WalStatus, Error> get_wal_status(std::string_view source_db_path);

    // The background job: waits `interval` (interruptibly — `stop_token`
    // wakes it immediately instead of waiting out the rest of the
    // interval), runs one run_backup_cycle, repeats, until `stop_token`
    // fires. Deliberately sleeps FIRST rather than backing up immediately
    // on startup: every test (and any offline path) that constructs a
    // Server is destroyed well within one interval, so its stop_token fires
    // during this initial wait and the thread exits having never touched
    // disk — no stray backups/ directories scattered across the test
    // suite's temp files, no online_backup pass against a database that's
    // about to close seconds later. A real, long-running kaarned still gets
    // its first backup after one interval, the same as every one after it.
    // A failed cycle is logged and swallowed — one bad cycle (e.g. a
    // transient disk error) must not kill the thread; the next interval
    // tries again.
    //
    // The log must keep the trail of why the DB was not backed up at a given
    // hour: every tick logs exactly one line to .kaarne/server.log (never std::cerr,
    // which is invisible on a stdio-transport server) — "backed up", or
    // "skipped: unchanged" (get_last_write_time matches the last
    // successful backup's), or the failure message. get_last_write_time
    // failing is treated as "assume changed" (backs up anyway) — the safe
    // default when the change-check itself is uncertain.
    //
    // Every tick ALSO logs one separate get_wal_status line
    // — unconditionally, regardless of whether this tick's backup ran or
    // was skipped as unchanged, since WAL growth is a question about the
    // live database, not about backup activity. This function is now only
    // ever started by the dashboard/HTTP process (Mcp/Server.cpp's own
    // Server::create gates it on KAARNE_HTTP_PORT: the dashboard
    // process only) — every other spawned kaarne.exe no longer calls this
    // at all, so there is nothing for THEM to log; the trail for "why
    // didn't THIS process back up" is simply that it never had a backup
    // thread to begin with (logged once, at startup, by Server::create
    // itself).
    //
    // The "periodic-backup"
    // ProgressTripwire slot is ticked after every completed backup step
    // (online_backup's on_step), not only when the sleep wakes — so the
    // hang watchdog's limit (max(3 x interval, threshold)) bounds the time
    // between two STEPS, not the length of the whole copy. A copy logs
    // `periodic-backup started`, then `periodic-backup finished
    // durationMs=... pages=... steps=... restarts=...` (or `failed ...
    // durationMs=...`). Scheduling decision, documented rather than a new
    // scheduler: the sleep at the top of the loop already starts AFTER the
    // previous copy returned, so the next copy always begins a full
    // `interval` after the END of the last one — copies can never run
    // back to back, however long one takes. When a copy takes longer than
    // `interval` the loop logs `periodic-backup overran cadence
    // durationMs=... intervalMs=...` so the trail shows the effective
    // cadence is copy time + interval, not interval.
    //
    // `superseded_retention_days`,
    // when set, is called once per tick (so a config edit applies on the next
    // tick, no restart) and the superseded-memory retention sweep
    // (run_memory_retention_tick below) runs right AFTER this tick's backup
    // step -- only when that step left a snapshot that holds the rows about
    // to be purged ("backed up" or "skipped: unchanged"); after a failed
    // backup it logs `memory-retention skipped reason=backup-failed` and
    // purges nothing. Empty (the default for tests and any caller without a
    // config) = no sweep at all.
    //
    // `start_gate` — a tick
    // does not START while start_gate.held() is true (the machine-wide gate
    // lock exists: a full test gate is running and the copy's disk burst
    // would inflate or fail its IO-sensitive cases). See
    // wait_for_backup_start_gate below. Empty `held` = never defers.
    struct BackupStartGate
    {
        std::function<bool()> held;  // true while the start must wait; empty = never
        std::string description;     // logged with the deferral, e.g. the resolved gate-lock dir
        std::chrono::seconds recheck = std::chrono::seconds(60);
        // The deferral cap: after this long the copy starts anyway, so a
        // gate that never ends (a stale lock dir) can never stop backups —
        // the "never five days without a backup" guarantee stays.
        std::chrono::seconds max_deferral = std::chrono::minutes(30);
        // Test seam: waits `recheck`, returns false when the wait ended
        // because `stop_token` fired. Empty = a real stop_token-
        // interruptible sleep.
        std::function<bool(std::stop_token, std::chrono::seconds)> sleep;
    };

    struct BackupGateWait
    {
        enum class Outcome
        {
            Clear,      // not held (now, or after some rechecks): start the copy
            CapReached, // held for max_deferral: start the copy anyway
            Stopped,    // the stop_token fired during the deferral
        };
        Outcome outcome = Outcome::Clear;
        int rechecks = 0;          // completed `recheck` waits
        long long deferred_ms = 0; // wall clock spent deferring
    };

    // Checks `gate.held()` before a copy; while it is true, waits
    // `gate.recheck` and checks again, at most max_deferral / recheck
    // times. Logs `periodic-backup deferred reason=gate-lock ...` when it
    // first defers, then `periodic-backup gate-lock cleared ...` or
    // `periodic-backup deferral cap reached ... starting anyway`. Never
    // throws: a held() that throws counts as "not held" (logged) — an
    // uncertain gate check must not cost a backup.
    [[nodiscard]] BackupGateWait wait_for_backup_start_gate(std::stop_token stop_token, const BackupStartGate& gate);

    void run_periodic_backup(
        std::stop_token stop_token,
        std::string source_db_path,
        std::filesystem::path backup_dir,
        std::chrono::seconds interval,
        int retention_count,
        std::function<int()> superseded_retention_days = {},
        BackupStartGate start_gate = {});

    // One real (not dry-run) pass of Storage::prune_superseded_memories
    // (MemoryRetention.hpp) with `retention_days`, on a NEW connection opened
    // onto `source_db_path` -- never the server's own db_/WriteQueue, the same
    // "independent connection" rule as online_backup (and as
    // Mcp::Server::run_periodic_worktree_reap): ~Server stops the WriteQueue
    // writer BEFORE this thread is joined, so a submit().get() from here
    // could wait forever on shutdown. The pass is one bounded transaction
    // (kSupersededPruneBatchLimit). Returns the one line to log
    // (format_superseded_prune_summary, or "memory-retention failed: ...");
    // never throws.
    //
    // While another connection holds the write lock the pass
    // retries in 250 ms busy slices up to the same 5 s ceiling (then
    // "memory-retention failed: ... locked", and the next tick tries again);
    // `stop_token` firing during that wait ends it within one slice with
    // "memory-retention stopped: ...; nothing purged", so a shutdown never
    // sits out the whole wait.
    [[nodiscard]] std::string run_memory_retention_tick(std::string_view source_db_path, int retention_days, std::stop_token stop_token = {});

    // =======================================================================
    // Backups become
    // optional, per-driver and user-controlled. The config surface
    // (storage.backup.*: enabled, interval_minutes, keep, dir,
    // quiet_while_gate, command; env > config.json > default) lives in
    // Orchestrator/RootsConfig.hpp; Storage only sees the resolved values as
    // BackupRunSettings, re-read at every run so a Settings change applies
    // without a restart.
    //
    // ONE thread (run_backup_service) runs BOTH the timer and "Back up now":
    // a manual request is a wake-up of that same thread, so two copies can
    // never run at once. Locking: BackupScheduler::mutex_ is a leaf -- it
    // guards the scheduler's own fields only; nothing under it calls out
    // (the interval source is read with no lock held, the copy and the
    // command run with no lock held). The thread never touches the server's
    // db()/dispatch_mutex_/WriteQueue (same independent-connection rule as
    // online_backup above).
    // =======================================================================

    // integrity_check on a fresh connection onto `backup_path` (never the live
    // database). Ok only when SQLite answers the single row "ok".
    [[nodiscard]] std::expected<void, Error> check_backup_integrity(const std::filesystem::path& backup_path);

    // The kaarne.db.backup-*.bak copies directly under `dir` (only names
    // is_backup_copy_file_name accepts), NEWEST first.
    // `created_at` is the copy's own UTC timestamp from its file name
    // ("YYYY-MM-DDTHH:MM:SSZ"). A missing dir is an empty list.
    struct BackupCopyInfo
    {
        std::filesystem::path path;
        std::uintmax_t bytes = 0;
        std::string created_at;
    };
    [[nodiscard]] std::vector<BackupCopyInfo> list_backup_copies(const std::filesystem::path& dir);

    enum class BackupTrigger
    {
        Timer,
        Manual,
    };
    [[nodiscard]] std::string_view backup_trigger_label(BackupTrigger trigger); // "timer" | "manual"

    // The effective settings one run uses (RootsConfig resolves them).
    struct BackupRunSettings
    {
        bool enabled = true;                          // the timer; a manual run ignores it
        std::chrono::seconds interval = kBackupInterval;
        int keep = 3;                                 // newest copies kept; <= 0 = all
        std::filesystem::path dir;                    // absolute
        bool quiet_while_gate = true;                 // timer runs defer while the gate lock is held
        std::string command;                          // "" = none
        std::string backend = "sqlite";               // storage backend label
        bool builtin_supported = true;                // the driver offers the online copy
        std::string builtin_refusal;                  // the honest text when it does not
        // Extra inherited env NAMES the command child keeps
        // beyond kBackupCommandKeptEnvNames -- the configured storage password env NAME (Server fills it
        // from storage.password_env). NAMES only, never a value.
        std::vector<std::string> inherit_env_names;
    };

    // The command hook's outcome. `exit_code` is empty when the command never
    // ran, timed out or was stopped (the child is killed by its own handle).
    struct BackupCommandResult
    {
        bool ran = false;
        std::optional<int> exit_code;
        bool timed_out = false;
        bool stopped = false;
        long long duration_ms = 0;
        std::string output_tail; // the last kBackupCommandOutputTailBytes of stdout+stderr (merged)
        std::string error;       // could not start / skipped reason; "" otherwise
    };

    inline constexpr std::size_t kBackupCommandOutputTailBytes = 4096;
    // The command's wall-clock cap: past it the child (and its job-tracked
    // descendants) is killed and the run fails with timed_out.
    inline constexpr std::chrono::minutes kBackupCommandTimeout{60};

    // Runs `command` through the platform shell (Windows: cmd.exe /d /s /c
    // "<command>"; POSIX: /bin/sh -c "<command>") in `cwd`, with `env` added
    // to its environment, polling every 250 ms: drains output into the tail,
    // calls `on_poll` (the caller's watchdog tick), and kills the child by its
    // own process handle on `timeout` or when `stop_token` fires (then waits
    // up to 5 s for it to go). Never throws.
    //
    // The child's environment is the daemon's startup
    // snapshot MINUS every inherited KAARNE_* name (the daemon's tokens, session ids, roots...) except
    // kBackupCommandKeptEnvNames and `keep_env_names` (the storage password env NAME); every other name
    // (PATH, SystemRoot, TEMP, proxies, AWS_*/RCLONE_*/PGPASSWORD...) is inherited unchanged, so real
    // backup tools keep working. Defence in depth against secret leakage into child tools and the
    // output tail, not a sandbox: the command is admin-authored and runs as the daemon user.
    using BackupCommandRunner = std::function<BackupCommandResult(
        const std::string& command, const std::vector<std::pair<std::string, std::string>>& env, const std::filesystem::path& cwd,
        std::chrono::milliseconds timeout, std::stop_token stop_token, const std::function<void()>& on_poll)>;
    [[nodiscard]] BackupCommandResult run_backup_command(
        const std::string& command, const std::vector<std::pair<std::string, std::string>>& env, const std::filesystem::path& cwd,
        std::chrono::milliseconds timeout, std::stop_token stop_token, const std::function<void()>& on_poll = {},
        const std::vector<std::string>& keep_env_names = {});

    // The names the command child always keeps: the four context overrides run_backup_once sets (they are applied before
    // the removals, so they must never be removed) and the home (a non-secret root a script may use to find its config).
    inline constexpr std::string_view kBackupCommandKeptEnvNames[] = {
        "KAARNE_BACKUP_FILE", "KAARNE_BACKUP_DIR", "KAARNE_BACKUP_BACKEND", "KAARNE_BACKUP_TRIGGER", "KAARNE_HOME"};

    // Pure policy over Platform::child_env_removals: every name in `inherited_names` that starts with
    // Brand::kEnvPrefix ("KAARNE_", the governed namespace) and is in neither kBackupCommandKeptEnvNames
    // nor `keep_names`, in input order, each once. `name_case` (default: this platform's env semantics --
    // Windows names compare case-insensitively, POSIX exactly, the same rule AgentProcess::spawn applies
    // to the removals) governs both the prefix and the keep comparison. Names outside the prefix are
    // never returned (the earlier second prefix is gone).
    // run_backup_command feeds it Platform::startup_environment_names() -- the NAMES of the one startup
    // snapshot the spawner builds the child from, never a live read.
    [[nodiscard]] std::vector<std::string> backup_command_env_removals(const std::vector<std::string>& inherited_names,
        const std::vector<std::string>& keep_names, Platform::EnvNameCase name_case = Platform::native_env_name_case());

    // One run's record -- what the Settings card's "last backup" line shows.
    struct BackupRunResult
    {
        BackupTrigger trigger = BackupTrigger::Timer;
        std::string started_at;  // ISO-8601 UTC, seconds
        std::string finished_at; // ISO-8601 UTC, seconds
        long long duration_ms = 0;
        bool ok = false;
        // "copied" (a new verified copy), "external" (backend without a built-in copy; the command is the
        // backup), "failed" (the copy or its integrity check failed), "stopped" (shutdown before/while copying).
        std::string builtin;
        std::optional<std::string> path; // the new copy
        std::uintmax_t bytes = 0;
        long long restarts = 0;
        long long steps = 0;
        int page_count = 0;
        long long deferred_ms = 0;
        std::string integrity = "not-run"; // "ok" | "failed" | "not-run"
        int pruned = 0;
        std::optional<std::string> error;
        std::optional<BackupCommandResult> command; // set when a command is configured
    };

    // One run with `settings`, serialized by the caller (run_backup_service):
    //  - builtin_supported: run_backup_cycle into settings.dir (one-pass copy,
    //    integrity_check, then prune to settings.keep); else builtin="external".
    //  - no built-in copy AND no command: ok=false, error = the builtin refusal
    //    ("no backup method") -- the UI never pretends.
    //  - command (when set, and the built-in copy did not fail): runs with env
    //    KAARNE_BACKUP_FILE (the new copy, "" on postgres), KAARNE_BACKUP_DIR,
    //    KAARNE_BACKUP_BACKEND, KAARNE_BACKUP_TRIGGER; ok requires exit code 0.
    // `runner` empty = run_backup_command. `on_step`/`stats` as run_backup_cycle.
    [[nodiscard]] BackupRunResult run_backup_once(
        std::string_view source_db_path, const BackupRunSettings& settings, BackupTrigger trigger, std::string_view timestamp,
        std::stop_token stop_token, const BackupCommandRunner& runner = {}, const std::function<void()>& on_progress = {},
        long long deferred_ms = 0);

    // The live schedule shared by the backup thread and the HTTP routes.
    class BackupScheduler
    {
    public:
        using Clock = std::chrono::steady_clock;

        // `interval_source` is called with NO lock held (it may read config.json).
        explicit BackupScheduler(std::function<std::chrono::seconds()> interval_source);

        BackupScheduler(const BackupScheduler&) = delete;
        BackupScheduler& operator=(const BackupScheduler&) = delete;

        enum class RunNow
        {
            Queued,         // the thread wakes and runs a manual backup
            AlreadyRunning, // a run (timer or manual) is in progress -- nothing queued
            AlreadyQueued,  // a manual run is already waiting
            Inactive,       // no backup thread in this process
        };
        [[nodiscard]] RunNow request_run_now();

        // Wake the waiting thread: it re-reads the interval and re-arms. Never blocks on IO.
        void notify_settings_changed();

        // ---- the timer run's gate deferral ----
        // A timer run is `running` from wait_next on, but while it only waits
        // for the gate lock (quiet_while_gate, up to the 30 min cap) no copy
        // runs: a manual request in that window is QUEUED (Queued, then
        // AlreadyQueued), not refused as AlreadyRunning, and ends the wait.
        // begin_gate_deferral() opens that window (the thread, after wait_next
        // returned Timer); end_gate_deferral() closes it and consumes a queued
        // request: the run becomes the Manual run (returns Manual; no gate
        // wait, no unchanged-skip), else it stays Timer.
        void begin_gate_deferral();
        [[nodiscard]] BackupTrigger end_gate_deferral();
        // True when a manual run is queued (the deferral should end).
        [[nodiscard]] bool manual_requested() const;
        // One gate recheck wait, on this scheduler's cv (no IO, mutex_ only
        // held by the wait itself): true when `duration` elapsed; false when
        // `stop_token` fired or a manual run was requested.
        [[nodiscard]] bool wait_gate_recheck(std::stop_token stop_token, std::chrono::seconds duration);

        // ---- the backup thread's side ----
        // Blocks until the timer is due or a manual run is requested; marks the
        // run as in progress. std::nullopt once `stop_token` fired.
        [[nodiscard]] std::optional<BackupTrigger> wait_next(std::stop_token stop_token);
        // Ends the in-progress run: the next timer run is due one interval from
        // now; `result` (when given) becomes the last result.
        void finish(std::optional<BackupRunResult> result);
        void set_active(bool active);

        struct Snapshot
        {
            bool active = false;
            bool running = false;
            std::optional<BackupTrigger> running_trigger;
            bool queued = false;
            bool waiting_for_gate = false; // a timer run waits for the gate lock; no copy runs yet
            std::optional<std::chrono::system_clock::time_point> next_timer_at; // nullopt while running or inactive
            std::optional<BackupRunResult> last;
            std::uint64_t generation = 0;
        };
        [[nodiscard]] Snapshot snapshot() const;

    private:
        std::function<std::chrono::seconds()> interval_source_;
        mutable std::mutex mutex_;
        std::condition_variable_any cv_;
        bool active_ = false;
        bool running_ = false;
        bool waiting_for_gate_ = false; // a timer run's gate deferral -- a manual request queues
        std::optional<BackupTrigger> running_trigger_;
        bool run_now_ = false;
        std::uint64_t generation_ = 0;
        Clock::time_point anchor_; // the end of the last run (or construction)
        std::optional<BackupRunResult> last_;
    };

    struct BackupServiceOptions
    {
        std::string source_db_path;
        // Re-read at every wake (no lock held) -- a Settings change applies at the next run.
        std::function<BackupRunSettings()> settings_source;
        // The shared schedule; empty = a private one (run_periodic_backup).
        BackupScheduler* scheduler = nullptr;
        std::function<int()> superseded_retention_days; // as run_periodic_backup
        BackupStartGate start_gate;                     // applied to TIMER runs while quiet_while_gate
        BackupCommandRunner command_runner;             // empty = run_backup_command
    };

    // The backup thread (dashboard/HTTP process only, Server::create). Sleeps
    // first (one interval) like run_periodic_backup; a timer tick while
    // `enabled` is false logs `periodic-backup skipped reason=disabled` and
    // runs nothing; a timer tick on an unchanged sqlite file logs `skipped
    // reason=unchanged` (also no command) -- unchanged means the same source
    // mtime AND the same dir as the last verified copy, so a dir change gets
    // its first copy at the next tick; a manual run always runs
    // and never waits for the gate, and a manual request made while a timer
    // run waits for the gate ends that wait and runs as the manual run.
    // Every run logs started/finished (or failed) lines
    // with the command's exit code. Marks the scheduler active for its
    // lifetime.
    void run_backup_service(std::stop_token stop_token, BackupServiceOptions options);
} // namespace kaarne::Storage
