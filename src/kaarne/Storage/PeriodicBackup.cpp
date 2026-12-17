// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/PeriodicBackup.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/Storage/LockTrace.hpp" // ScopedProgressSlot

#include "kaarne/LogPath.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp" // AgentProcess for the backup command hook (run_backup_command)
#include "kaarne/Platform/Process.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/MemoryRetention.hpp"
#include "kaarne/Storage/Schema.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Utf8Path.hpp"


#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <regex>
#include <thread>
#include <tuple>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        // Pages per sqlite3_backup_step call: -1 = the whole database in ONE
        // step.
        // SQLite restarts an online
        // backup from page 1 whenever another connection writes the source
        // between two steps, so a small page count against a busy writer
        // restarts a large copy on nearly every commit. One step holds one
        // read transaction on this dedicated source connection for the
        // whole copy, so it cannot restart; in WAL mode writers are not
        // blocked by it (the WAL just cannot checkpoint past that snapshot
        // until the copy ends). The trade-offs — stop_token and the
        // tripwire tick only at the step's boundaries — are documented in
        // PeriodicBackup.hpp.
        constexpr int kBackupStepPages = -1;

        // SQLITE_BUSY/SQLITE_LOCKED just means a writer briefly held a
        // conflicting lock — not a real failure, "try again shortly."
        // busy_timeout (set on the source connection below) already
        // absorbs the common case; this is the belt for whatever's left.
        constexpr std::chrono::milliseconds kBackupRetryDelay{50};

        // The BUSY/LOCKED retry loop below needs an upper bound —
        // without one a sufficiently persistent lock holder
        // (another kaarne.exe process) could keep sqlite3_backup_step retrying
        // forever, past the point a clean shutdown wants this loop to
        // stop, blocking Server's implicit join on backup_thread_
        // indefinitely.
        //
        // Bounded here at the same 5000ms already chosen a few lines below
        // for the source connection's own `PRAGMA busy_timeout` in
        // online_backup — that value is this file's own already-established
        // "how long is it reasonable to wait out lock contention on this
        // connection" budget, so reusing it here (rather than inventing a
        // new number) keeps both waits consistent. Once this ceiling has
        // elapsed, whatever's holding the lock has already outlasted the
        // ordinary case busy_timeout is meant to absorb, and this is no
        // longer "try again shortly" — the give-up path returns the BUSY/
        // LOCKED error, which run_backup_cycle's caller already logs and
        // treats as one skipped cycle (see run_periodic_backup's
        // "periodic-backup failed" log line), not a fatal condition.
        //
        // Deliberately NOT Retry.hpp's own retry_on_busy 3-attempts/
        // 50-250ms-jitter shape: that helper is sized for a single short
        // statement retried inline on a request thread that's blocking
        // Server's global dispatch_mutex_ for every other concurrent
        // request while it waits — minimizing wait time there matters.
        // This loop runs on its own independent backup thread/connection
        // that never touches dispatch_mutex_ (see this file's header
        // comment), so there is no equivalent pressure to keep the wait
        // short; the real constraint here is shutdown responsiveness,
        // handled by the stop_token check in the loop below, not request
        // latency.
        constexpr std::chrono::milliseconds kBackupRetryCeiling{5000};

        // Naming convention this whole module commits to — used both when
        // writing (run_backup_cycle) and when deciding what's eligible for
        // pruning (prune_backups), so the two can never drift apart.
        // The one name a copy has: the name test, the listing and the pruner recognise nothing else.
        constexpr std::string_view kBackupPrefix = "kaarne.db.backup-";
        constexpr std::string_view kBackupSuffix = ".bak";
        // The stamp between them, as run_backup_cycle's callers format it:
        // "YYYYMMDD-HHMMSS" (std::format "{:%Y%m%d-%H%M%S}").
        constexpr std::size_t kBackupStampLength = 15;
        constexpr std::size_t kBackupStampDashAt = 8;
        // run_backup_cycle writes "<copy name>.partial" and renames it to the copy name only
        // after integrity_check, so a copy in progress never has a name is_backup_copy_file_name accepts.
        constexpr std::string_view kBackupPartialSuffix = ".partial";

        // PeriodicBackup logs failures to a file, not only std::cerr
        // — which is invisible on a stdio-transport server, which is most of
        // them. Same format/fallback-path convention as Mcp::Server::
        // write_lifecycle_log (Server.cpp) — deliberately NOT shared code
        // with it (Storage:: must not depend on Mcp::), same "multiple
        // independent writers into one file" precedent
        // ToolsOrchestrator.cpp's own write_tools_log already established.
        void write_backup_log(std::string_view line)
        {
            // Routed through the shared root
            // resolver (kaarne/LogPath.hpp) instead of a bare cwd-relative
            // fopen(".kaarne/server.log").
            kaarne::append_server_log_line(line);
        }

        // A stop_token-interruptible sleep (nothing notifies the cv; it only
        // exists so a shutdown wakes the wait at once). false = stopped.
        bool interruptible_sleep(std::stop_token stop_token, std::chrono::seconds duration)
        {
            std::mutex wait_mutex;
            std::condition_variable_any wait_cv;
            std::unique_lock lock(wait_mutex);
            wait_cv.wait_for(lock, stop_token, duration, [] { return false; });
            return !stop_token.stop_requested();
        }
    } // namespace

    std::expected<std::filesystem::file_time_type, Error> get_last_write_time(std::string_view db_path)
    {
        const std::filesystem::path main_path = kaarne::path_from_utf8(db_path);
        std::error_code ec;
        if (!std::filesystem::exists(main_path, ec))
        {
            return std::unexpected(Error{.code = 0, .message = "get_last_write_time: \"" + std::string(db_path) + "\" does not exist"});
        }
        auto latest = std::filesystem::last_write_time(main_path, ec);
        if (ec)
        {
            return std::unexpected(Error{.code = 0, .message = "get_last_write_time: could not stat \"" + std::string(db_path) + "\": " + ec.message()});
        }
        // WAL mode appends new commits to -wal; it may not touch the main
        // file's own mtime at all until the next checkpoint — a missing
        // -wal file (nothing written since the last checkpoint, or a
        // connection that's never opened this DB) is not an error, just
        // "nothing to add to the main file's own timestamp."
        const std::filesystem::path wal_path = main_path.string() + "-wal";
        std::error_code wal_ec;
        if (std::filesystem::exists(wal_path, wal_ec))
        {
            auto wal_time = std::filesystem::last_write_time(wal_path, wal_ec);
            if (!wal_ec && wal_time > latest)
            {
                latest = wal_time;
            }
        }
        return latest;
    }

    std::expected<void, Error> online_backup(
        std::string_view source_db_path, std::string_view destination_path, std::stop_token stop_token, const BackupStepCallback& on_step,
        BackupCopyStats* stats_out)
    {
        BackupCopyStats local_stats;
        BackupCopyStats& stats = stats_out != nullptr ? *stats_out : local_stats;
        stats = BackupCopyStats{};

        // A fresh connection, not the caller's own — see PeriodicBackup.hpp's
        // top comment for why this is the whole point.
        auto source = Database::create(source_db_path);
        if (!source)
        {
            // sqlite3_backup_* is a separate C API that doesn't go through
            // Statement.cpp's shared sqlite_error() helper, so this
            // propagates source.error().code (already the real rc,
            // Database::create's own fix) rather than re-hardcoding 0 when
            // wrapping it into a new message.
            return std::unexpected(Error{
                .code = source.error().code,
                .message = "online_backup: could not open source \"" + std::string(source_db_path) + "\": " + source.error().message,
            });
        }
        // Never routed through ensure_schema (a backup source must not run
        // migrations against the live file), so it needs its own
        // busy_timeout — same value/reasoning as Schema.cpp's. The
        // same "PRAGMA busy_timeout=5000;" text, through the driver.
        if (auto r = source->set_busy_timeout(5000); !r)
        {
            return std::unexpected(r.error());
        }

        // sqlite3_open_v2's CREATE flag makes this the destination file —
        // it starts out empty; sqlite3_backup_* below is what actually
        // copies the schema and data into it.
        auto dest = Database::create(destination_path);
        if (!dest)
        {
            return std::unexpected(Error{
                .code = dest.error().code,
                .message = "online_backup: could not create destination \"" + std::string(destination_path) + "\": " + dest.error().message,
            });
        }

        // The online-backup API is the driver's
        // (SqliteDriver.cpp: sqlite3_backup_init/step/finish, same calls and
        // error texts as this function would make itself); the policy -- step
        // size, BUSY/LOCKED retry ceiling, stop token, progress ticks, the
        // log lines -- stays here, unchanged.
        auto backup = source->connection().begin_backup_to(dest->connection());
        if (!backup)
        {
            return std::unexpected(backup.error());
        }

        // A shutdown request is
        // honoured at the call boundary before the copy. Once the single
        // step below is running it runs to the end (SQLite checks nothing
        // in between); ~Server's jthread join waits for at most that copy.
        if (stop_token.stop_requested())
        {
            stats.stopped = true;
            write_backup_log("online_backup: not starting the copy, shutdown requested");
            return std::unexpected(Error{.code = 0, .message = "online_backup: shutdown requested before the copy began"});
        }

        BackupStep step;
        // Wall-clock ceiling, not an attempt counter — kBackupRetryDelay is
        // a constant, but a ceiling stated in time rather than "however
        // many attempts that div's out to today" survives that constant
        // ever changing without silently drifting the actual wait budget.
        // With the single step below this bounds the BUSY/LOCKED retries of
        // that one call (a step(-1) that got BUSY copied nothing yet).
        const auto retry_deadline = std::chrono::steady_clock::now() + kBackupRetryCeiling;
        int last_remaining = -1;
        do
        {
            step = (*backup)->step(kBackupStepPages);
            if (step.state == BackupStep::State::Progress || step.state == BackupStep::State::Done)
            {
                ++stats.steps;
                stats.page_count = step.page_count;
                // Kept as a tripwire for the trail: a step that copied pages
                // always lowers `remaining` unless SQLite restarted the copy
                // from page 1, which one step(-1) cannot do. `>=`, not `>`:
                // a restart right after the first step lands on the SAME
                // remaining, so a `>` comparison would miss back-to-back
                // restarts and under-report the storm.
                if (last_remaining >= 0 && step.remaining >= last_remaining)
                {
                    ++stats.restarts;
                    write_backup_log(std::format(
                        "online_backup: copy restarted from page 1 (source written by another connection) restart={} remaining={} pageCount={}",
                        stats.restarts, step.remaining, step.page_count));
                }
                last_remaining = step.remaining;
                if (on_step)
                {
                    // pages were copied — that is progress, and
                    // the caller (run_periodic_backup) ticks its tripwire slot
                    // here. A BUSY/LOCKED retry below is deliberately NOT
                    // reported: waiting on a lock is not progress.
                    on_step(step.remaining, step.page_count);
                }
            }
            if (step.state == BackupStep::State::Busy)
            {
                // Checked BETWEEN backup_step attempts, same idiom
                // run_periodic_backup's own outer loop already uses
                // (stop_token.stop_requested() checked explicitly rather
                // than folded into the wait) — a shutdown request must cut
                // this off immediately, not only be noticed once the whole
                // cycle finally returns.
                if (stop_token.stop_requested())
                {
                    stats.stopped = true;
                    write_backup_log(std::format(
                        "online_backup: retry loop stopping early, shutdown requested mid-retry (sqlite rc {})", step.code));
                    break;
                }
                if (std::chrono::steady_clock::now() >= retry_deadline)
                {
                    write_backup_log(std::format(
                        "online_backup: retry loop giving up after {}ms of persistent BUSY/LOCKED (sqlite rc {})",
                        kBackupRetryCeiling.count(), step.code));
                    break;
                }
                std::this_thread::sleep_for(kBackupRetryDelay);
            }
        } while (step.state == BackupStep::State::Progress || step.state == BackupStep::State::Busy);

        // The step's failure when it never reached Done, else the release's.
        auto finished = (*backup)->finish();
        backup->reset();
        if (stats.stopped)
        {
            return std::unexpected(Error{.code = 0, .message = "online_backup: shutdown requested while retrying BUSY/LOCKED"});
        }
        return finished;
    }

    namespace
    {
        // The "YYYYMMDD-HHMMSS" stamp of an exact copy name, or empty.
        [[nodiscard]] std::string_view backup_copy_stamp(std::string_view file_name)
        {
            // The exact name, not prefix+suffix -- see the header.
            if (file_name.size() != kBackupPrefix.size() + kBackupStampLength + kBackupSuffix.size() || !file_name.starts_with(kBackupPrefix) ||
                !file_name.ends_with(kBackupSuffix))
            {
                return {};
            }
            const std::string_view stamp = file_name.substr(kBackupPrefix.size(), kBackupStampLength);
            for (std::size_t i = 0; i < stamp.size(); ++i)
            {
                const bool ok = i == kBackupStampDashAt ? stamp[i] == '-' : (stamp[i] >= '0' && stamp[i] <= '9');
                if (!ok)
                {
                    return {};
                }
            }
            return stamp;
        }

        // Oldest first by stamp.
        [[nodiscard]] bool backup_copy_older(const std::filesystem::path& a, const std::filesystem::path& b)
        {
            const std::string a_name = kaarne::utf8_string(a.filename());
            const std::string b_name = kaarne::utf8_string(b.filename());
            const std::string_view a_stamp = backup_copy_stamp(a_name);
            const std::string_view b_stamp = backup_copy_stamp(b_name);
            return a_stamp != b_stamp ? a_stamp < b_stamp : a_name < b_name;
        }
    } // namespace

    bool is_backup_copy_file_name(std::string_view file_name)
    {
        return !backup_copy_stamp(file_name).empty();
    }

    bool is_backup_partial_file_name(std::string_view file_name)
    {
        return file_name.ends_with(kBackupPartialSuffix) &&
               is_backup_copy_file_name(file_name.substr(0, file_name.size() - kBackupPartialSuffix.size()));
    }

    namespace
    {
        // The copy being written, and the SQLite side files its connection may leave beside it.
        void remove_backup_partial(const std::filesystem::path& partial)
        {
            for (const char* side : {"", "-journal", "-wal", "-shm"})
            {
                std::error_code ec;
                std::filesystem::remove(std::filesystem::path(partial.string() + side), ec);
            }
        }

        // A crash (or a kill) mid-copy leaves its .partial (and maybe its -journal) behind; nothing ever lists,
        // counts or restores one, so each cycle starts by removing them. Best-effort: a partial another process is
        // writing right now is left alone on Windows -- SQLite opens it without FILE_SHARE_DELETE, so the delete is
        // refused and ignored here.
        int remove_leftover_backup_partials(const std::filesystem::path& backup_dir)
        {
            std::vector<std::filesystem::path> leftovers;
            std::error_code ec;
            for (std::filesystem::directory_iterator it(backup_dir, ec), end; !ec && it != end; it.increment(ec))
            {
                std::string name = kaarne::utf8_string(it->path().filename());
                for (const std::string_view side : {"-journal", "-wal", "-shm"})
                {
                    if (name.ends_with(side))
                    {
                        name.resize(name.size() - side.size());
                        break;
                    }
                }
                if (is_backup_partial_file_name(name))
                {
                    leftovers.push_back(it->path());
                }
            }
            int removed = 0;
            for (const auto& leftover : leftovers)
            {
                std::error_code remove_ec;
                if (std::filesystem::remove(leftover, remove_ec) && !remove_ec)
                {
                    ++removed;
                }
            }
            return removed;
        }
    } // namespace

    std::expected<void, Error> prune_backups(const std::filesystem::path& backup_dir, int retention_count, int* pruned_out)
    {
        if (pruned_out != nullptr)
        {
            *pruned_out = 0;
        }
        if (retention_count <= 0)
        {
            return {}; // "keep everything" — see the header's own reasoning
        }

        std::error_code exists_ec;
        if (!std::filesystem::exists(backup_dir, exists_ec))
        {
            return {}; // nothing written yet
        }

        std::vector<std::filesystem::path> backups;
        std::error_code iter_ec;
        std::filesystem::directory_iterator it(backup_dir, iter_ec);
        if (iter_ec)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "prune_backups: could not list \"" + kaarne::utf8_string(backup_dir) + "\": " + iter_ec.message(),
            });
        }
        for (const auto& entry : it)
        {
            const std::string filename = kaarne::utf8_string(entry.path().filename());
            if (entry.is_regular_file() && is_backup_copy_file_name(filename))
            {
                backups.push_back(entry.path());
            }
        }

        if (backups.size() <= static_cast<std::size_t>(retention_count))
        {
            return {};
        }

        // The stamps sort chronologically (zero-padded timestamp), so
        // ordering by the stamp is oldest-first with no need to stat
        // anything.
        std::sort(backups.begin(), backups.end(), backup_copy_older);

        const std::size_t excess = backups.size() - static_cast<std::size_t>(retention_count);
        for (std::size_t i = 0; i < excess; ++i)
        {
            // Best-effort: one failed delete shouldn't fail the whole call
            // — this bounds growth, it doesn't guarantee exactly N remain.
            std::error_code remove_ec;
            if (std::filesystem::remove(backups[i], remove_ec) && pruned_out != nullptr)
            {
                ++*pruned_out;
            }
        }
        return {};
    }

    std::expected<WalStatus, Error> get_wal_status(std::string_view source_db_path)
    {
        WalStatus status{};

        // Plain stat, no PRAGMA needed to read a file's own byte size — a
        // missing -wal file (nothing written since the last checkpoint)
        // just leaves wal_bytes at its 0 default, not an error.
        const std::filesystem::path wal_path = kaarne::path_from_utf8(source_db_path).string() + "-wal";
        std::error_code exists_ec;
        if (std::filesystem::exists(wal_path, exists_ec) && !exists_ec)
        {
            std::error_code size_ec;
            const auto size = std::filesystem::file_size(wal_path, size_ec);
            if (!size_ec)
            {
                status.wal_bytes = size;
            }
        }

        // A fresh connection, never the caller's own — same reasoning as
        // online_backup above (must never contend with dispatch_mutex_-
        // guarded request handling).
        auto conn = Database::create(source_db_path);
        if (!conn)
        {
            return std::unexpected(Error{
                .code = conn.error().code,
                .message = "get_wal_status: could not open \"" + std::string(source_db_path) + "\": " + conn.error().message,
            });
        }

        auto checkpoint_stmt = Statement::create(*conn, "PRAGMA wal_checkpoint(PASSIVE);");
        if (!checkpoint_stmt)
        {
            return std::unexpected(checkpoint_stmt.error());
        }
        auto stepped = checkpoint_stmt->step();
        if (!stepped)
        {
            return std::unexpected(stepped.error());
        }
        // A row is expected on success; a missing row (e.g. an in-memory
        // database with no WAL to speak of) just leaves the checkpoint_*
        // fields at their 0 defaults rather than treating it as an error.
        if (*stepped)
        {
            status.checkpoint_busy = checkpoint_stmt->column_int64(0);
            status.checkpoint_log_frames = checkpoint_stmt->column_int64(1);
            status.checkpoint_checkpointed_frames = checkpoint_stmt->column_int64(2);
        }
        return status;
    }

    std::expected<std::filesystem::path, Error> run_backup_cycle(
        std::string_view source_db_path, const std::filesystem::path& backup_dir, std::string_view timestamp, int retention_count,
        std::stop_token stop_token, const BackupStepCallback& on_step, BackupCopyStats* stats)
    {
        std::error_code mkdir_ec;
        std::filesystem::create_directories(backup_dir, mkdir_ec);
        if (mkdir_ec)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "run_backup_cycle: could not create \"" + kaarne::utf8_string(backup_dir) + "\": " + mkdir_ec.message(),
            });
        }

        // The copy is written as "<copy name>.partial" and renamed to the copy name only after
        // integrity_check. While it runs (its last act is one fsync of the whole file, which stalls any open/stat of
        // it for seconds on a multi-GB database) nothing lists, counts, prunes or restores it, and the Settings card's
        // GET /api/storage/backup never touches it.
        const std::filesystem::path destination = backup_dir / (std::string(kBackupPrefix) + std::string(timestamp) + std::string(kBackupSuffix));
        const std::filesystem::path partial = destination.string() + std::string(kBackupPartialSuffix);
        // The crash rule: a .partial left by a dead copy is removed when the next cycle starts.
        if (const int leftovers = remove_leftover_backup_partials(backup_dir); leftovers > 0)
        {
            write_backup_log(std::format("periodic-backup removed {} leftover .partial file(s) of an earlier copy in {}", leftovers, kaarne::utf8_string(backup_dir)));
        }
        if (auto backed_up = online_backup(source_db_path, kaarne::utf8_string(partial), stop_token, on_step, stats); !backed_up)
        {
            // A failed backup can still leave a partial/empty destination
            // file behind (sqlite3_open_v2's CREATE flag creates it before
            // backup_init/step can ever fail) — it never had the copy name,
            // and is removed here rather than left for the next cycle.
            remove_backup_partial(partial);
            return std::unexpected(backed_up.error());
        }

        // older copies are pruned only after
        // the new one passed integrity_check -- a bad copy must never cost a
        // good one. A shutdown between the copy and the check removes the
        // unverified .partial -- it would never have been named a copy -- and
        // prunes nothing.
        if (stop_token.stop_requested())
        {
            remove_backup_partial(partial);
            if (stats != nullptr)
            {
                stats->stopped = true;
            }
            write_backup_log("periodic-backup integrity check skipped (shutdown requested); the unverified copy was removed, nothing pruned: " +
                             kaarne::utf8_string(partial));
            return std::unexpected(Error{.code = 0, .message = "shutdown requested before integrity_check: the unverified copy was removed and nothing was pruned"});
        }
        if (auto verified = check_backup_integrity(partial); !verified)
        {
            if (stats != nullptr)
            {
                stats->integrity = "failed";
            }
            remove_backup_partial(partial);
            return std::unexpected(Error{
                .code = verified.error().code,
                .message = "integrity_check failed on the new copy (removed; older copies kept, nothing pruned): " + verified.error().message});
        }
        // Verified (and closed): this is the one moment the copy gets its name.
        {
            std::error_code rename_ec;
            std::filesystem::rename(partial, destination, rename_ec);
            if (rename_ec)
            {
                remove_backup_partial(partial);
                return std::unexpected(Error{
                    .code = 0,
                    .message = "run_backup_cycle: could not name the verified copy \"" + kaarne::utf8_string(destination) + "\": " + rename_ec.message()});
            }
        }
        if (stats != nullptr)
        {
            stats->integrity = "ok";
        }

        if (auto pruned = prune_backups(backup_dir, retention_count, stats != nullptr ? &stats->pruned : nullptr); !pruned)
        {
            return std::unexpected(pruned.error());
        }
        // The copies a schema migration took go down to the newest one here too,
        // after a verified periodic copy exists -- same dir, same exact-name rule as backup_before_migration's prune.
        {
            const int pruned_pre_migration = prune_pre_migration_backups(backup_dir);
            if (stats != nullptr)
            {
                stats->pruned_pre_migration = pruned_pre_migration;
            }
        }

        return destination;
    }

    std::string run_memory_retention_tick(std::string_view source_db_path, int retention_days, std::stop_token stop_token)
    {
        try
        {
            if (retention_days == 0)
            {
                SupersededPruneReport disabled;
                disabled.disabled = true;
                return format_superseded_prune_summary(disabled);
            }
            auto db = Database::create(source_db_path);
            if (!db)
            {
                return "memory-retention failed: could not open database: " + db.error().message;
            }
            // The wait for another writer's lock is the same 5 s ceiling as before, taken in
            // slices so a shutdown ends it within one slice (as online_backup's BUSY loop does) instead of
            // sitting out SQLite's whole busy_timeout. A BUSY pass wrote nothing (its BEGIN IMMEDIATE failed or
            // its transaction rolled back), so running it again is safe.
            constexpr int kRetentionBusySliceMs = 250;
            if (auto r = db->set_busy_timeout(kRetentionBusySliceMs); !r)
            {
                return "memory-retention failed: busy_timeout: " + r.error().message;
            }
            SupersededPruneOptions options;
            options.retention_days = retention_days;
            options.dry_run = false;
            const auto retry_deadline = std::chrono::steady_clock::now() + kBackupRetryCeiling;
            while (true)
            {
                auto report = prune_superseded_memories(*db, options);
                if (report)
                {
                    return format_superseded_prune_summary(*report);
                }
                if (!is_busy(report.error()) || std::chrono::steady_clock::now() >= retry_deadline)
                {
                    return "memory-retention failed: " + report.error().message;
                }
                if (stop_token.stop_requested())
                {
                    return "memory-retention stopped: shutdown requested while another writer held the database (" + report.error().message +
                           "); nothing purged";
                }
            }
        }
        catch (const std::exception& e)
        {
            return std::string("memory-retention failed: exception: ") + e.what();
        }
    }

    BackupGateWait wait_for_backup_start_gate(std::stop_token stop_token, const BackupStartGate& gate)
    {
        BackupGateWait out;
        if (!gate.held)
        {
            return out;
        }
        const auto is_held = [&]() -> bool {
            try
            {
                return gate.held();
            }
            catch (const std::exception& e)
            {
                write_backup_log(std::string("periodic-backup gate-lock check failed, treating as clear: ") + e.what());
                return false;
            }
        };
        const auto recheck = std::max(gate.recheck, std::chrono::seconds(1));
        const long long max_rechecks = std::max<long long>(0, gate.max_deferral.count() / recheck.count());
        const auto started = std::chrono::steady_clock::now();
        const auto elapsed_ms = [&] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        };

        // Interruptible real sleep unless the caller (a test) supplied one.
        const auto sleep_once = [&]() -> bool {
            return gate.sleep ? gate.sleep(stop_token, recheck) : interruptible_sleep(stop_token, recheck);
        };

        while (is_held())
        {
            if (out.rechecks == 0)
            {
                write_backup_log(std::format(
                    "periodic-backup deferred reason=gate-lock lock={} recheckSec={} maxDeferralSec={}", gate.description, recheck.count(),
                    gate.max_deferral.count()));
            }
            if (out.rechecks >= max_rechecks)
            {
                out.outcome = BackupGateWait::Outcome::CapReached;
                out.deferred_ms = elapsed_ms();
                write_backup_log(std::format(
                    "periodic-backup deferral cap reached deferredMs={} rechecks={} maxDeferralSec={} lock={}, starting anyway", out.deferred_ms,
                    out.rechecks, gate.max_deferral.count(), gate.description));
                return out;
            }
            if (!sleep_once())
            {
                out.outcome = BackupGateWait::Outcome::Stopped;
                out.deferred_ms = elapsed_ms();
                return out;
            }
            ++out.rechecks;
        }
        out.deferred_ms = elapsed_ms();
        if (out.rechecks > 0)
        {
            write_backup_log(std::format("periodic-backup gate-lock cleared deferredMs={} rechecks={}", out.deferred_ms, out.rechecks));
        }
        return out;
    }

    namespace
    {
        [[nodiscard]] std::string iso_utc(std::chrono::system_clock::time_point at)
        {
            return std::format("{:%Y-%m-%dT%H:%M:%SZ}", std::chrono::floor<std::chrono::seconds>(at));
        }

        // The watchdog limit is max(3 x cadence, threshold): never below the
        // hourly default, so a short interval cannot turn one long copy or
        // command into a false `periodic STALLED`.
        [[nodiscard]] std::chrono::milliseconds backup_slot_cadence(std::chrono::seconds interval)
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::max<std::chrono::seconds>(interval, kBackupInterval));
        }

        // A file timestamp no copy in `dir` already uses (a manual run right
        // after a timer run can land in the same second).
        [[nodiscard]] std::string unique_backup_timestamp(const std::filesystem::path& dir)
        {
            auto at = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
            for (int attempt = 0; attempt < 60; ++attempt, at += std::chrono::seconds(1))
            {
                const std::string timestamp = std::format("{:%Y%m%d-%H%M%S}", at);
                std::error_code ec;
                const std::filesystem::path copy = dir / (std::string(kBackupPrefix) + timestamp + std::string(kBackupSuffix));
                if (!std::filesystem::exists(copy, ec) && !std::filesystem::exists(copy.string() + std::string(kBackupPartialSuffix), ec))
                {
                    return timestamp;
                }
            }
            return std::format("{:%Y%m%d-%H%M%S}", at);
        }

        [[nodiscard]] std::string command_summary(const std::optional<BackupCommandResult>& command)
        {
            if (!command)
            {
                return "none";
            }
            if (command->exit_code)
            {
                return "exit:" + std::to_string(*command->exit_code);
            }
            if (command->timed_out)
            {
                return "timed-out";
            }
            if (command->stopped)
            {
                return "stopped";
            }
            return "not-run";
        }

        [[nodiscard]] std::chrono::seconds read_interval(const std::function<std::chrono::seconds()>& source)
        {
            if (!source)
            {
                return kBackupInterval;
            }
            try
            {
                return std::max(std::chrono::seconds(0), source());
            }
            catch (const std::exception&)
            {
                return kBackupInterval;
            }
        }
    } // namespace

    std::expected<void, Error> check_backup_integrity(const std::filesystem::path& backup_path)
    {
        auto db = Database::create(kaarne::utf8_string(backup_path));
        if (!db)
        {
            return std::unexpected(Error{.code = db.error().code, .message = "could not open the copy: " + db.error().message});
        }
        auto statement = Statement::create(*db, "PRAGMA integrity_check;");
        if (!statement)
        {
            return std::unexpected(statement.error());
        }
        std::string first;
        int rows = 0;
        while (true)
        {
            auto stepped = statement->step();
            if (!stepped)
            {
                return std::unexpected(stepped.error());
            }
            if (!*stepped)
            {
                break;
            }
            if (rows++ == 0)
            {
                first = statement->column_text(0);
            }
        }
        if (rows == 1 && first == "ok")
        {
            return {};
        }
        return std::unexpected(Error{.code = 0, .message = "integrity_check reported: " + (first.empty() ? std::string("no rows") : first)});
    }

    std::vector<BackupCopyInfo> list_backup_copies(const std::filesystem::path& dir)
    {
        std::vector<BackupCopyInfo> copies;
        std::error_code ec;
        std::filesystem::directory_iterator it(dir, ec);
        if (ec)
        {
            return copies;
        }
        for (const auto& entry : it)
        {
            // The name first: an entry that is not a copy (a .partial in progress, a lookalike) is never stat'ed.
            const std::string name = kaarne::utf8_string(entry.path().filename());
            std::error_code type_ec;
            if (!is_backup_copy_file_name(name) || !entry.is_regular_file(type_ec))
            {
                continue;
            }
            BackupCopyInfo info;
            info.path = entry.path();
            std::error_code size_ec;
            const auto bytes = entry.file_size(size_ec);
            info.bytes = size_ec ? 0 : bytes;
            // "YYYYMMDD-HHMMSS" right after the prefix (is_backup_copy_file_name checked it) -> "YYYY-MM-DDTHH:MM:SSZ".
            const std::string stamp(backup_copy_stamp(name));
            info.created_at = stamp.substr(0, 4) + "-" + stamp.substr(4, 2) + "-" + stamp.substr(6, 2) + "T" + stamp.substr(9, 2) + ":" +
                              stamp.substr(11, 2) + ":" + stamp.substr(13, 2) + "Z";
            copies.push_back(std::move(info));
        }
        std::sort(copies.begin(), copies.end(), [](const BackupCopyInfo& a, const BackupCopyInfo& b) { return backup_copy_older(b.path, a.path); });
        return copies;
    }

    std::string_view backup_trigger_label(BackupTrigger trigger)
    {
        return trigger == BackupTrigger::Manual ? "manual" : "timer";
    }

    std::vector<std::string> backup_command_env_removals(
        const std::vector<std::string>& inherited_names, const std::vector<std::string>& keep_names, Platform::EnvNameCase name_case)
    {
        // The policy is data; the matching is Platform's mechanism.
        Platform::ChildEnvAllowList allow_list{std::string(Brand::kEnvPrefix), keep_names};
        allow_list.allowed_names.insert(
            allow_list.allowed_names.end(), std::begin(kBackupCommandKeptEnvNames), std::end(kBackupCommandKeptEnvNames));
        return Platform::child_env_removals(inherited_names, allow_list, name_case);
    }

    BackupCommandResult run_backup_command(
        const std::string& command, const std::vector<std::pair<std::string, std::string>>& env, const std::filesystem::path& cwd,
        std::chrono::milliseconds timeout, std::stop_token stop_token, const std::function<void()>& on_poll,
        const std::vector<std::string>& keep_env_names)
    {
        BackupCommandResult out;
        const auto started = std::chrono::steady_clock::now();
        const auto elapsed_ms = [&] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        };
        try
        {
            // cmd.exe /d /s /c "<command>" on Windows, /bin/sh -c "<command>" on POSIX.
            Platform::CommandSpec spec = Platform::shell_command(command);
            spec.cwd = cwd;
            spec.env_overrides = env;
            // Strip the inherited KAARNE_* names (header comment). The override names are
            // kept by name: removals apply after overrides (AgentProcess::spawn), and a keep entry also
            // protects an override name passed in `env` that kBackupCommandKeptEnvNames does not list.
            {
                std::vector<std::string> keep = keep_env_names;
                for (const auto& [name, value] : env)
                {
                    keep.push_back(name);
                }
                spec.env_removals = backup_command_env_removals(Platform::startup_environment_names(), keep);
            }
            // The one narrow Orchestrator:: dependency in this file, the same deliberate exception
            // BuildJobStore.cpp / AgentSessionStore.cpp document: the job-tracked spawn whose kill()
            // acts on this child's own handle (and its job members), never on a process name.
            auto process = Orchestrator::AgentProcess::spawn(spec, "periodic-backup-command");
            if (!process)
            {
                out.error = "could not start the command: " + process.error().message;
                out.duration_ms = elapsed_ms();
                return out;
            }
            out.ran = true;
            std::string tail;
            const auto append = [&tail](const std::string& chunk) {
                tail += chunk;
                if (tail.size() > 2 * kBackupCommandOutputTailBytes)
                {
                    tail.erase(0, tail.size() - kBackupCommandOutputTailBytes);
                }
            };
            const auto deadline = started + timeout;
            while (true)
            {
                if (const auto code = (*process)->wait(250); code)
                {
                    out.exit_code = *code;
                    break;
                }
                append((*process)->read_output());
                if (on_poll)
                {
                    on_poll();
                }
                if (stop_token.stop_requested())
                {
                    out.stopped = true;
                    break;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    out.timed_out = true;
                    break;
                }
            }
            if (!out.exit_code)
            {
                (*process)->kill();
                const bool reaped = (*process)->wait(5000).has_value();
                write_backup_log(std::format(
                    "periodic-backup command killed pid={} reason={} afterMs={} reaped={}", (*process)->pid().value_or(-1),
                    out.timed_out ? "timeout" : "shutdown", elapsed_ms(), reaped ? "yes" : "no-still-exiting"));
            }
            append((*process)->read_output());
            if (tail.size() > kBackupCommandOutputTailBytes)
            {
                tail.erase(0, tail.size() - kBackupCommandOutputTailBytes);
            }
            out.output_tail = std::move(tail);
        }
        catch (const std::exception& e)
        {
            out.error = std::string("the command runner failed: ") + e.what();
        }
        out.duration_ms = elapsed_ms();
        return out;
    }

    BackupRunResult run_backup_once(
        std::string_view source_db_path, const BackupRunSettings& settings, BackupTrigger trigger, std::string_view timestamp,
        std::stop_token stop_token, const BackupCommandRunner& runner, const std::function<void()>& on_progress, long long deferred_ms)
    {
        BackupRunResult result;
        result.trigger = trigger;
        result.deferred_ms = deferred_ms;
        result.started_at = iso_utc(std::chrono::system_clock::now());
        const auto started = std::chrono::steady_clock::now();

        bool copy_ok = false;
        if (settings.builtin_supported)
        {
            BackupCopyStats stats;
            const BackupStepCallback on_step = [&on_progress](int, int) {
                if (on_progress)
                {
                    on_progress();
                }
            };
            auto cycle = run_backup_cycle(source_db_path, settings.dir, timestamp, settings.keep, stop_token, on_step, &stats);
            result.restarts = stats.restarts;
            result.steps = stats.steps;
            result.page_count = stats.page_count;
            result.integrity = stats.integrity;
            result.pruned = stats.pruned;
            if (stats.pruned_pre_migration > 0)
            {
                write_backup_log(std::format("periodic-backup pruned {} pre-migration file(s) in {}: the newest {} copy kept",
                    stats.pruned_pre_migration, kaarne::utf8_string(settings.dir), kPreMigrationBackupKeep));
            }
            if (!cycle)
            {
                result.builtin = stats.stopped ? "stopped" : "failed";
                result.error = cycle.error().message;
            }
            else
            {
                result.builtin = "copied";
                result.path = kaarne::utf8_string(*cycle);
                std::error_code size_ec;
                const auto bytes = std::filesystem::file_size(*cycle, size_ec);
                result.bytes = size_ec ? 0 : bytes;
                // A cycle that returns a path has renamed a copy that passed integrity_check; a shutdown
                // before the check is an error (stats.stopped) with the unverified .partial removed.
                copy_ok = result.integrity == "ok";
            }
        }
        else
        {
            result.builtin = "external";
            copy_ok = true;
            if (settings.command.empty())
            {
                result.error = settings.builtin_refusal.empty()
                                   ? "no backup method: the " + settings.backend + " backend has no built-in copy and storage.backup.command is empty"
                                   : "no backup method: " + settings.builtin_refusal;
            }
        }

        if (!settings.command.empty())
        {
            BackupCommandResult command;
            if (!copy_ok)
            {
                command.error = "skipped: the built-in copy did not complete";
            }
            else if (stop_token.stop_requested())
            {
                command.stopped = true;
                command.error = "skipped: shutdown requested";
            }
            else
            {
                std::error_code mkdir_ec;
                std::filesystem::create_directories(settings.dir, mkdir_ec);
                // The new spelling only; the old twin is dropped. A user's backup script reads these four names.
                const std::string file = result.path.value_or("");
                const std::string dir = kaarne::utf8_string(settings.dir);
                const std::string trigger_label(backup_trigger_label(trigger));
                const std::vector<std::pair<std::string, std::string>> env{
                    {"KAARNE_BACKUP_FILE", file},
                    {"KAARNE_BACKUP_DIR", dir},
                    {"KAARNE_BACKUP_BACKEND", settings.backend},
                    {"KAARNE_BACKUP_TRIGGER", trigger_label},
                };
                const std::filesystem::path cwd = mkdir_ec ? std::filesystem::path{} : settings.dir;
                command = runner ? runner(settings.command, env, cwd, kBackupCommandTimeout, stop_token, on_progress)
                                 : run_backup_command(settings.command, env, cwd, kBackupCommandTimeout, stop_token, on_progress,
                                       settings.inherit_env_names);
            }
            result.command = command;
        }

        if (result.command)
        {
            result.ok = copy_ok && result.command->exit_code == 0;
            if (!result.ok && !result.error)
            {
                const BackupCommandResult& c = *result.command;
                if (c.exit_code)
                {
                    result.error = "the backup command exited with code " + std::to_string(*c.exit_code);
                }
                else if (c.timed_out)
                {
                    result.error = std::format("the backup command did not finish within {} minutes and was killed", kBackupCommandTimeout.count());
                }
                else if (c.stopped)
                {
                    result.error = "the backup command was stopped by shutdown";
                }
                else
                {
                    result.error = c.error.empty() ? std::string("the backup command did not run") : c.error;
                }
            }
        }
        else
        {
            result.ok = copy_ok && settings.builtin_supported;
        }

        result.finished_at = iso_utc(std::chrono::system_clock::now());
        result.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        return result;
    }

    // ---- BackupScheduler ----------------------------------------------------
    BackupScheduler::BackupScheduler(std::function<std::chrono::seconds()> interval_source)
        : interval_source_(std::move(interval_source)), anchor_(Clock::now())
    {
    }

    BackupScheduler::RunNow BackupScheduler::request_run_now()
    {
        {
            const std::lock_guard lock(mutex_);
            if (!active_)
            {
                return RunNow::Inactive;
            }
            // A timer run that only waits for the gate lock is not a
            // running copy -- the request queues and ends that wait.
            if (running_ && !waiting_for_gate_)
            {
                return RunNow::AlreadyRunning;
            }
            if (run_now_)
            {
                return RunNow::AlreadyQueued;
            }
            run_now_ = true;
        }
        cv_.notify_all();
        return RunNow::Queued;
    }

    void BackupScheduler::notify_settings_changed()
    {
        {
            const std::lock_guard lock(mutex_);
            ++generation_;
        }
        cv_.notify_all();
    }

    std::optional<BackupTrigger> BackupScheduler::wait_next(std::stop_token stop_token)
    {
        while (!stop_token.stop_requested())
        {
            const std::chrono::seconds interval = read_interval(interval_source_); // no lock held: may read config.json
            std::unique_lock lock(mutex_);
            const std::uint64_t seen = generation_;
            const Clock::time_point deadline = anchor_ + interval;
            cv_.wait_until(lock, stop_token, deadline, [&] { return run_now_ || generation_ != seen; });
            if (stop_token.stop_requested())
            {
                return std::nullopt;
            }
            if (run_now_)
            {
                run_now_ = false;
                running_ = true;
                running_trigger_ = BackupTrigger::Manual;
                return BackupTrigger::Manual;
            }
            if (generation_ != seen)
            {
                continue; // a settings change: re-read the interval and re-arm
            }
            if (Clock::now() >= deadline)
            {
                running_ = true;
                running_trigger_ = BackupTrigger::Timer;
                return BackupTrigger::Timer;
            }
        }
        return std::nullopt;
    }

    void BackupScheduler::begin_gate_deferral()
    {
        const std::lock_guard lock(mutex_);
        waiting_for_gate_ = running_;
    }

    BackupTrigger BackupScheduler::end_gate_deferral()
    {
        const std::lock_guard lock(mutex_);
        waiting_for_gate_ = false;
        if (run_now_)
        {
            run_now_ = false;
            running_trigger_ = BackupTrigger::Manual;
            return BackupTrigger::Manual;
        }
        return running_trigger_.value_or(BackupTrigger::Timer);
    }

    bool BackupScheduler::manual_requested() const
    {
        const std::lock_guard lock(mutex_);
        return run_now_;
    }

    bool BackupScheduler::wait_gate_recheck(std::stop_token stop_token, std::chrono::seconds duration)
    {
        std::unique_lock lock(mutex_);
        const bool woken = cv_.wait_for(lock, stop_token, duration, [&] { return run_now_; });
        return !woken && !stop_token.stop_requested();
    }

    void BackupScheduler::finish(std::optional<BackupRunResult> result)
    {
        const std::lock_guard lock(mutex_);
        running_ = false;
        waiting_for_gate_ = false;
        running_trigger_.reset();
        anchor_ = Clock::now();
        if (result)
        {
            last_ = std::move(result);
        }
    }

    void BackupScheduler::set_active(bool active)
    {
        const std::lock_guard lock(mutex_);
        active_ = active;
        if (!active)
        {
            run_now_ = false;
        }
    }

    BackupScheduler::Snapshot BackupScheduler::snapshot() const
    {
        const std::chrono::seconds interval = read_interval(interval_source_); // no lock held
        const std::lock_guard lock(mutex_);
        Snapshot out;
        out.active = active_;
        out.running = running_;
        out.running_trigger = running_trigger_;
        out.queued = run_now_;
        out.waiting_for_gate = waiting_for_gate_;
        out.last = last_;
        out.generation = generation_;
        if (active_ && !running_)
        {
            const auto remaining = (anchor_ + interval) - Clock::now();
            out.next_timer_at = std::chrono::system_clock::now() +
                                std::chrono::duration_cast<std::chrono::system_clock::duration>(std::max(remaining, Clock::duration::zero()));
        }
        return out;
    }

    // ---- the backup thread ---------------------------------------------------
    void run_backup_service(std::stop_token stop_token, BackupServiceOptions options)
    {
        std::unique_ptr<BackupScheduler> own_scheduler;
        BackupScheduler* scheduler = options.scheduler;
        if (scheduler == nullptr)
        {
            own_scheduler = std::make_unique<BackupScheduler>([source = options.settings_source] { return source().interval; });
            scheduler = own_scheduler.get();
        }
        scheduler->set_active(true);
        struct Deactivate
        {
            BackupScheduler* scheduler;
            ~Deactivate() { scheduler->set_active(false); }
        } deactivate{scheduler};

        const auto read_settings = [&]() -> std::optional<BackupRunSettings> {
            try
            {
                return options.settings_source();
            }
            catch (const std::exception& e)
            {
                write_backup_log(std::string("periodic-backup settings could not be read, skipping this run: ") + e.what());
                return std::nullopt;
            }
        };

        // min() = "no successful backup yet this process lifetime".
        auto last_backed_up_time = std::filesystem::file_time_type::min();
        // The dir that verified copy went to. "Unchanged"
        // means this dir already holds the source's current state -- a dir change
        // (the user's Settings edit) must get its first copy without a DB write.
        std::filesystem::path last_backed_up_dir;

        // Ticked per wake, per gate recheck, after the
        // copy and per command poll; the cadence follows the configured interval.
        const auto initial = read_settings();
        ScopedProgressSlot progress_slot("periodic-backup", backup_slot_cadence(initial ? initial->interval : kBackupInterval));

        while (true)
        {
            std::optional<BackupTrigger> trigger = scheduler->wait_next(stop_token);
            if (!trigger)
            {
                return;
            }
            progress_slot.tick();
            const auto loaded = read_settings();
            if (!loaded)
            {
                scheduler->finish(std::nullopt);
                continue;
            }
            const BackupRunSettings& settings = *loaded;
            progress_slot.set_cadence(backup_slot_cadence(settings.interval));

            // The trail says why no backup ran this hour.
            if (*trigger == BackupTrigger::Timer && !settings.enabled)
            {
                write_backup_log("periodic-backup skipped reason=disabled");
                if (options.superseded_retention_days)
                {
                    write_backup_log("memory-retention skipped reason=backup-disabled");
                }
                scheduler->finish(std::nullopt);
                continue;
            }

            // A TIMER run does not
            // start while the gate lock is held (quiet_while_gate) -- rechecked,
            // capped. A manual run is the user's explicit ask and starts now.
            //
            // While it waits, "Back up now" is queued
            // (not refused) and ends the wait -- each recheck sleep is a wait on
            // the scheduler's cv that the request wakes, and end_gate_deferral()
            // turns this run into that manual run (no further gate wait).
            long long deferred_ms = 0;
            if (*trigger == BackupTrigger::Timer && settings.quiet_while_gate)
            {
                BackupStartGate gate = options.start_gate;
                gate.sleep = [&progress_slot, scheduler, inner = options.start_gate.sleep](std::stop_token token, std::chrono::seconds duration) {
                    bool slept = false;
                    if (!scheduler->manual_requested())
                    {
                        // The test seam stands in for the real wait; a request made during it still ends the deferral.
                        slept = inner ? inner(token, duration) && !scheduler->manual_requested() : scheduler->wait_gate_recheck(token, duration);
                    }
                    progress_slot.tick();
                    return slept;
                };
                scheduler->begin_gate_deferral();
                const BackupGateWait gate_wait = wait_for_backup_start_gate(stop_token, gate);
                trigger = scheduler->end_gate_deferral();
                if (stop_token.stop_requested() || (gate_wait.outcome == BackupGateWait::Outcome::Stopped && *trigger == BackupTrigger::Timer))
                {
                    scheduler->finish(std::nullopt);
                    return;
                }
                if (*trigger == BackupTrigger::Manual)
                {
                    write_backup_log(std::format(
                        "periodic-backup timer deferral ended by a manual run request deferredMs={} rechecks={}; running it as the manual run",
                        gate_wait.deferred_ms, gate_wait.rechecks));
                }
                else
                {
                    deferred_ms = gate_wait.deferred_ms;
                }
            }

            // WAL growth is a question about the live sqlite file.
            if (settings.builtin_supported)
            {
                if (auto wal_status = get_wal_status(options.source_db_path); wal_status)
                {
                    write_backup_log(std::format(
                        "wal-status wal_bytes={} checkpoint_busy={} checkpoint_log_frames={} checkpoint_checkpointed_frames={}",
                        wal_status->wal_bytes, wal_status->checkpoint_busy, wal_status->checkpoint_log_frames,
                        wal_status->checkpoint_checkpointed_frames));
                }
                else
                {
                    write_backup_log("wal-status check failed: " + wal_status.error().message);
                }
            }

            // Only when the newest
            // Kaarne-made snapshot holds the rows a purge would remove.
            const auto run_retention = [&](const std::string& skip_reason) {
                if (!options.superseded_retention_days || stop_token.stop_requested())
                {
                    return;
                }
                if (!skip_reason.empty())
                {
                    write_backup_log("memory-retention skipped reason=" + skip_reason);
                    return;
                }
                int days = kDefaultSupersededRetentionDays;
                try
                {
                    days = options.superseded_retention_days();
                }
                catch (const std::exception& e)
                {
                    write_backup_log(std::string("memory-retention skipped reason=config-error: ") + e.what());
                    return;
                }
                write_backup_log(run_memory_retention_tick(options.source_db_path, days, stop_token));
                progress_slot.tick();
            };

            std::optional<std::filesystem::file_time_type> write_time;
            if (settings.builtin_supported)
            {
                const auto checked = get_last_write_time(options.source_db_path);
                if (*trigger == BackupTrigger::Timer && checked && *checked == last_backed_up_time && settings.dir == last_backed_up_dir)
                {
                    write_backup_log("periodic-backup skipped reason=unchanged");
                    scheduler->finish(std::nullopt);
                    run_retention("");
                    continue;
                }
                if (!checked)
                {
                    write_backup_log("periodic-backup last-write-time check failed, backing up anyway: " + checked.error().message);
                }
                else
                {
                    write_time = *checked;
                }
            }

            const std::string timestamp = unique_backup_timestamp(settings.dir);
            write_backup_log(std::format(
                "periodic-backup started trigger={} timestamp={} deferredMs={} backend={} builtin={} command={}", backup_trigger_label(*trigger),
                timestamp, deferred_ms, settings.backend, settings.builtin_supported ? "yes" : "no", settings.command.empty() ? "none" : "set"));
            BackupRunResult result = run_backup_once(
                options.source_db_path, settings, *trigger, timestamp, stop_token, options.command_runner, [&progress_slot] { progress_slot.tick(); },
                deferred_ms);
            progress_slot.tick(); // the wait for the next run starts from here

            const std::string command_part = command_summary(result.command);
            if (result.ok)
            {
                write_backup_log(std::format(
                    "periodic-backup finished trigger={} durationMs={} builtin={} pages={} steps={} restarts={} bytes={} deferredMs={} "
                    "integrity={} pruned={} command={} path={}",
                    backup_trigger_label(*trigger), result.duration_ms, result.builtin, result.page_count, result.steps, result.restarts,
                    result.bytes, result.deferred_ms, result.integrity, result.pruned, command_part, result.path.value_or("")));
            }
            else
            {
                write_backup_log(std::format(
                    "periodic-backup failed trigger={} durationMs={} builtin={} steps={} restarts={} integrity={} command={}: {}",
                    backup_trigger_label(*trigger), result.duration_ms, result.builtin, result.steps, result.restarts, result.integrity,
                    command_part, result.error.value_or("unknown error")));
            }
            const bool snapshot_current = result.builtin == "copied" && result.integrity == "ok";
            if (snapshot_current && write_time)
            {
                last_backed_up_time = *write_time;
                last_backed_up_dir = settings.dir;
            }
            const std::string retention_skip = snapshot_current               ? std::string()
                                               : result.builtin == "external" ? std::string("no-builtin-copy")
                                                                              : std::string("backup-failed");
            const long long duration_ms = result.duration_ms;
            scheduler->finish(std::move(result));
            run_retention(retention_skip);

            // The next timer run is one interval after
            // this run ENDED; leave the trail when a run outlasted the cadence.
            const long long interval_ms = std::chrono::duration_cast<std::chrono::milliseconds>(settings.interval).count();
            if (*trigger == BackupTrigger::Timer && duration_ms > interval_ms)
            {
                write_backup_log(std::format(
                    "periodic-backup overran cadence durationMs={} intervalMs={} nextCopyInMs={}", duration_ms, interval_ms, interval_ms));
            }
        }
    }

    void run_periodic_backup(
        std::stop_token stop_token,
        std::string source_db_path,
        std::filesystem::path backup_dir,
        std::chrono::seconds interval,
        int retention_count,
        std::function<int()> superseded_retention_days,
        BackupStartGate start_gate)
    {
        // The fixed-settings form of run_backup_service (the
        // sqlite built-in copy, the timer on, gate deferral on, no command) --
        // kept so the gate-deferral tests keep pinning the loop.
        BackupServiceOptions options;
        options.source_db_path = std::move(source_db_path);
        options.settings_source = [backup_dir = std::move(backup_dir), interval, retention_count] {
            BackupRunSettings settings;
            settings.enabled = true;
            settings.interval = interval;
            settings.keep = retention_count;
            settings.dir = backup_dir;
            settings.quiet_while_gate = true;
            return settings;
        };
        options.superseded_retention_days = std::move(superseded_retention_days);
        options.start_gate = std::move(start_gate);
        run_backup_service(stop_token, std::move(options));
    }
    namespace
    {
        // A waiter sits behind a whole copy of a large database, then finds it made.
        constexpr int kPreMigrationLockWaitMs = 30 * 60 * 1000;
    } // namespace

    // Newest first (highest target version, then highest source). Best-effort like
    // prune_backups: it exists to bound growth, never fails the migration it protects.
    int prune_pre_migration_backups(const std::filesystem::path& dir)
    {
        int removed = 0;
        {
            // Written and recognised as kaarne.db.pre-migration-... only.
            static const std::regex kCopy(R"(kaarne\.db\.pre-migration-v(\d+)-to-v(\d+)\.bak)");
            static const std::regex kLeftover(R"(kaarne\.db\.pre-migration-v\d+-to-v\d+\.bak\.\d+\.tmp)");
            std::vector<std::tuple<int, int, std::filesystem::path>> copies;
            std::error_code ec;
            for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
            {
                const std::string name = kaarne::utf8_string(it->path().filename());
                std::smatch match;
                if (std::regex_match(name, match, kCopy))
                {
                    copies.emplace_back(std::stoi(match[2].str()), std::stoi(match[1].str()), it->path());
                }
                else if (std::regex_match(name, kLeftover))
                {
                    std::error_code age_ec;
                    const auto written = std::filesystem::last_write_time(it->path(), age_ec);
                    if (!age_ec && std::filesystem::file_time_type::clock::now() - written > std::chrono::hours(24) &&
                        std::filesystem::remove(it->path(), age_ec))
                    {
                        ++removed;
                    }
                }
            }
            std::sort(copies.rbegin(), copies.rend());
            for (std::size_t i = kPreMigrationBackupKeep; i < copies.size(); ++i)
            {
                std::error_code remove_ec;
                if (std::filesystem::remove(std::get<2>(copies[i]), remove_ec))
                {
                    ++removed;
                }
            }
        }
        return removed;
    }

    std::uintmax_t pre_migration_required_bytes(std::uintmax_t database_and_wal_bytes)
    {
        const std::uintmax_t margin = std::max<std::uintmax_t>(
            database_and_wal_bytes / 100 * kPreMigrationMarginPercent + database_and_wal_bytes % 100 * kPreMigrationMarginPercent / 100,
            kPreMigrationMarginMinBytes);
        const std::uintmax_t limit = std::numeric_limits<std::uintmax_t>::max();
        return database_and_wal_bytes > limit - margin ? limit : database_and_wal_bytes + margin;
    }

    std::string pre_migration_postgres_warning(std::string_view step)
    {
        return "WARN pre-migration backup: " + std::string(step) +
               " - PostgreSQL has no built-in pre-migration copy; the operator must have an external backup (pg_dump or storage.backup.command) before this upgrade";
    }

    std::expected<std::optional<std::filesystem::path>, Error> backup_before_migration(
        Database& db, std::string_view database_path, const std::function<std::filesystem::path()>& backup_dir,
        const PreMigrationBackupSeams& seams)
    {
        using Result = std::optional<std::filesystem::path>;
        const auto log = [&seams](std::string_view line) {
            if (seams.log)
            {
                seams.log(line);
            }
            else
            {
                write_backup_log(line);
            }
        };
        if (db.dialect() == Dialect::Sqlite && database_path == ":memory:")
        {
            return Result{};
        }
        // apply_session_settings prepares `PRAGMA journal_mode=WAL` before it sets its own
        // busy_timeout, so two openers of an idle database can get "database is locked" there
        // (reproduced by the two-openers test). Ask for the same 5000 ms first on this path.
        if (db.dialect() == Dialect::Sqlite)
        {
            if (auto r = db.set_busy_timeout(5000); !r)
            {
                return std::unexpected(Error{.code = r.error().code, .message = "pre-migration backup: busy_timeout: " + r.error().message});
            }
        }
        // The same call ensure_schema makes first: the session PRAGMAs on a SQLite file, the catalog shapes on Postgres.
        if (auto r = db.apply_session_settings(); !r)
        {
            return std::unexpected(Error{.code = r.error().code, .message = "pre-migration backup: session settings: " + r.error().message});
        }
        const auto pending = [&db]() -> std::expected<int, Error> {
            auto version = schema_version(db);
            if (!version)
            {
                return version;
            }
            return *version > 0 && *version < kSchemaVersion ? *version : 0;
        };
        auto from = pending();
        if (!from)
        {
            return std::unexpected(Error{.code = from.error().code, .message = "pre-migration backup: reading the schema version: " + from.error().message});
        }
        if (*from == 0)
        {
            return Result{};
        }
        const std::string step = "v" + std::to_string(*from) + " to v" + std::to_string(kSchemaVersion);
        if (db.dialect() != Dialect::Sqlite)
        {
            log(pre_migration_postgres_warning(step));
            return Result{};
        }
        if (brand_env("SKIP_PRE_MIGRATION_BACKUP") == "1")
        {
            write_backup_log("pre-migration backup: " + step + " SKIPPED by KAARNE_SKIP_PRE_MIGRATION_BACKUP=1");
            return Result{};
        }

        const std::filesystem::path dir = backup_dir();
        std::error_code mkdir_ec;
        std::filesystem::create_directories(dir, mkdir_ec);
        if (mkdir_ec)
        {
            return std::unexpected(Error{.code = 0, .message = "pre-migration backup: could not create \"" + kaarne::utf8_string(dir) + "\": " + mkdir_ec.message()});
        }

        auto lock = Database::create(kaarne::utf8_string(dir / "kaarne.db.pre-migration.lock"));
        if (!lock)
        {
            return std::unexpected(Error{.code = lock.error().code, .message = "pre-migration backup: could not open the lock file: " + lock.error().message});
        }
        if (auto r = lock->set_busy_timeout(kPreMigrationLockWaitMs); !r)
        {
            return std::unexpected(Error{.code = r.error().code, .message = "pre-migration backup: arming the lock wait: " + r.error().message});
        }
        if (auto r = lock->execute("BEGIN EXCLUSIVE;"); !r)
        {
            return std::unexpected(Error{.code = r.error().code, .message = "pre-migration backup: another process held the copy lock for too long: " + r.error().message});
        }

        // Re-read under the lock: whoever held it may have copied and already migrated.
        from = pending();
        if (!from)
        {
            return std::unexpected(Error{.code = from.error().code, .message = "pre-migration backup: re-reading the schema version: " + from.error().message});
        }
        if (*from == 0)
        {
            return Result{};
        }
        const std::string final_name = "kaarne.db.pre-migration-v" + std::to_string(*from) + "-to-v" + std::to_string(kSchemaVersion) + ".bak";
        const std::filesystem::path destination = dir / final_name;
        std::error_code exists_ec;
        if (std::filesystem::exists(destination, exists_ec))
        {
            return Result{destination}; // a copy of this very step, verified when it was made
        }

        // Free-space precheck: refuse before the copy writes a byte rather than die mid-copy with a raw sqlite error.
        {
            std::error_code size_ec;
            const std::filesystem::path source = kaarne::path_from_utf8(database_path);
            const std::uintmax_t db_bytes = std::filesystem::file_size(source, size_ec);
            std::expected<std::uintmax_t, std::error_code> available = std::unexpected(size_ec);
            std::uintmax_t needed = 0;
            if (!size_ec)
            {
                std::error_code wal_ec;
                const std::uintmax_t wal_bytes = std::filesystem::file_size(source.string() + "-wal", wal_ec); // absent = 0
                needed = pre_migration_required_bytes(db_bytes + (wal_ec ? 0 : wal_bytes));
                if (seams.available_bytes)
                {
                    available = seams.available_bytes(dir);
                }
                else
                {
                    std::error_code space_ec;
                    const std::filesystem::space_info info = std::filesystem::space(dir, space_ec);
                    available = space_ec ? std::expected<std::uintmax_t, std::error_code>(std::unexpected(space_ec))
                                         : std::expected<std::uintmax_t, std::error_code>(info.available);
                }
            }
            if (!available)
            {
                log("WARN pre-migration backup: " + step + " - could not read the free space for \"" + kaarne::utf8_string(dir) + "\" (" +
                    available.error().message() + "); copying without the space check");
            }
            else if (*available < needed)
            {
                constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
                return std::unexpected(Error{
                    .code = 0,
                    .message = std::format("pre-migration backup needs {:.1f} GB free in {}, only {:.1f} GB available - free space or set storage.backup.dir to a larger volume",
                                           static_cast<double>(needed) / kGiB, kaarne::utf8_string(dir), static_cast<double>(*available) / kGiB)});
            }
        }

        const std::filesystem::path partial = dir / (final_name + "." + std::to_string(current_process_id()) + ".tmp");
        const auto discard = [&partial] {
            std::error_code remove_ec;
            std::filesystem::remove(partial, remove_ec);
        };
        const auto started_at = std::chrono::steady_clock::now();
        write_backup_log("pre-migration backup: " + step + " copying to " + kaarne::utf8_string(destination));
        if (auto copied = online_backup(database_path, kaarne::utf8_string(partial)); !copied)
        {
            discard();
            return std::unexpected(Error{.code = copied.error().code, .message = "pre-migration backup: " + copied.error().message});
        }
        // Scoped: the copy is closed before anything renames or deletes it (Windows).
        auto copied_version = [&partial]() -> std::expected<int, Error> {
            auto copy = Database::create(kaarne::utf8_string(partial));
            if (!copy)
            {
                return std::unexpected(copy.error());
            }
            return schema_version(*copy);
        }();
        if (!copied_version)
        {
            discard();
            return std::unexpected(Error{.code = copied_version.error().code, .message = "pre-migration backup: could not read the copy: " + copied_version.error().message});
        }
        if (*copied_version != *from)
        {
            // Another opener migrated between the check above and the copy's snapshot, past this
            // lock (only KAARNE_SKIP_PRE_MIGRATION_BACKUP=1 does that). Nothing is left to protect.
            discard();
            write_backup_log("pre-migration backup: " + step + " abandoned, the database already reads v" + std::to_string(*copied_version));
            return Result{};
        }
        if (auto verified = check_backup_integrity(partial); !verified)
        {
            discard();
            return std::unexpected(Error{.code = verified.error().code, .message = "pre-migration backup: integrity_check failed on the copy: " + verified.error().message});
        }
        std::error_code rename_ec;
        std::filesystem::rename(partial, destination, rename_ec);
        if (rename_ec)
        {
            discard();
            return std::unexpected(Error{.code = 0, .message = "pre-migration backup: could not name the copy \"" + kaarne::utf8_string(destination) + "\": " + rename_ec.message()});
        }
        (void)prune_pre_migration_backups(dir);
        write_backup_log(std::format("pre-migration backup: {} done in {} ms: {}", step,
                                     std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started_at).count(),
                                     kaarne::utf8_string(destination)));
        return Result{destination};
    }
} // namespace kaarne::Storage
