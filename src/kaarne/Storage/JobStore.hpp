// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The job table (schema v141) and the
// runner of phased jobs.
//
// Two kinds of row, told apart by `source`:
//
//   * 'task'   -- a TaskRegistry run (index, ingest, embed). The process that
//                 runs it writes a start row (status running) and a final
//                 summary row (done / failed / cancelled, the counts and the
//                 warning and error samples in report_json) -- nothing more,
//                 and never resumable: the per-file extraction cache already
//                 makes a re-run cheap. Retention: the newest
//                 kJobTaskRetention finished task rows.
//   * 'runner' -- a phased job of JobRunner below.
//                 Its life:
//
//                   dry_run -> awaiting_confirmation -> prepared -> running -> done
//                                    |  (confirm with      |  (holds,     |
//                                    |   expectedCount)    |   backup)    +-> interrupted (a restart; a cancel
//                                    v                     v              |    while it runs) -> resume -> running
//                                 cancelled             cancelled         +-> failed (a batch errored) -> resume
//
//                 'undone' is reserved for a job reversed by its inverse
//                 job; nothing in this file writes it.
//                 Never pruned.
//
// Readers: GET /api/jobs/list and /api/jobs/:id (Mcp/JobRoutes), the
// /api/events "job" family. Writers: these functions, always through the
// WriteQueue in the server (the store itself is connection-agnostic, like
// every other Storage store).

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace kaarne::Storage
{
    class WriteQueue;

    // The newest finished source='task' rows kept by prune_task_jobs (every
    // summary write prunes). Runner rows are never pruned.
    inline constexpr int kJobTaskRetention = 1000;
    // At most this many warning / error samples are stored on a summary row
    // (the counts stay uncapped) -- the TaskRegistry's own sample bound.
    inline constexpr std::size_t kJobSampleLimit = 20;

    // The process that runs a row: its pid and its start token
    // (Platform::current_start_token, opaque). The boot reconcile closes a
    // 'running' row only when this process is gone.
    struct JobOwner
    {
        std::int64_t pid = 0;
        std::int64_t start_token = 0;
    };

    struct JobRow
    {
        std::string job_id;
        std::string kind;
        std::string source; // "task" | "runner"
        std::string status;
        std::string description;
        std::vector<std::string> repos; // repos_json
        std::string params_json = "{}";
        std::string report_json; // empty = none yet
        std::optional<std::int64_t> expected_count;
        std::string phase;        // runner: the phase to run next ("" = the first); empty for a task row
        std::string phase_cursor; // runner: where in that phase ("" = its start)
        std::int64_t batches = 0; // runner: batches committed so far
        std::string backup_path;  // runner: the verified copy taken before the first writing phase
        std::string created_by;   // "principal:<id>" | "operator" | ""
        std::string created_at;
        std::string started_at;
        std::string finished_at;
        std::string updated_at;
        std::int64_t warning_count = 0;
        std::int64_t error_count = 0;
        std::string error;
        std::optional<std::int64_t> owner_pid;
        std::optional<std::int64_t> owner_start_token;
    };

    [[nodiscard]] bool is_job_status(std::string_view status);
    // done, undone, cancelled; and failed for a task row (a failed runner job can be resumed).
    [[nodiscard]] bool job_status_is_final(std::string_view source, std::string_view status);
    // A runner job holds its repos in these states.
    [[nodiscard]] bool job_status_holds(std::string_view status);

    // ---- task rows (TaskRegistry runs) ---------------------------------------

    struct JobTaskStart
    {
        std::string job_id; // the TaskRegistry task id
        std::string kind;   // "index" | "ingest" | "embed" | ...
        std::string description;
        std::string repo; // "" = none
        std::string created_by;
        std::string started_at; // "YYYY-MM-DD HH:MM:SS"
        std::int64_t files_total = 0;
        JobOwner owner;
    };
    // INSERT a 'running' task row; a row of that id already there is left as it is.
    [[nodiscard]] std::expected<void, Error> record_task_job_start(Database& db, const JobTaskStart& start);

    struct JobTaskSummary
    {
        JobTaskStart start;  // repeated, so a summary whose start row never landed still makes a whole row
        std::string status;  // done | failed | cancelled
        std::string outcome; // completed | completed_with_warnings | completed_with_errors | failed | cancelled
        std::string finished_at;
        std::int64_t files_processed = 0;
        std::int64_t files_skipped = 0;
        std::int64_t files_warned = 0;
        std::int64_t files_errored = 0;
        std::vector<std::string> warnings; // samples (cut to kJobSampleLimit)
        std::vector<std::string> errors;   // samples (cut to kJobSampleLimit)
    };
    // Upserts the final row: status, finished_at, the counts, report_json
    // {outcome, filesTotal, filesProcessed, filesSkipped, filesWarned,
    // filesErrored, warnings[], errors[]}, error = the first error sample.
    // Then prunes task rows to kJobTaskRetention.
    [[nodiscard]] std::expected<void, Error> record_task_job_summary(Database& db, const JobTaskSummary& summary);

    // Keeps the newest `keep` FINISHED task rows (by finished_at), deletes the
    // rest. Running task rows and every runner row are never touched.
    [[nodiscard]] std::expected<int, Error> prune_task_jobs(Database& db, int keep = kJobTaskRetention);

    // ---- every row -------------------------------------------------------------

    [[nodiscard]] std::expected<std::optional<JobRow>, Error> get_job(Database& db, std::string_view job_id);

    struct JobListFilter
    {
        std::vector<std::string> statuses; // empty = every status
        std::string kind;                  // "" = every kind
        std::string source;                // "" = both
        int limit = 50;                    // clamped to 1..500
        int offset = 0;
    };
    // Newest first (created_at, then job_id, both descending).
    [[nodiscard]] std::expected<std::vector<JobRow>, Error> list_jobs(Database& db, const JobListFilter& filter);

    // Boot recovery: every 'running' row whose owner is not alive (as
    // `owner_alive(pid, start_token)` says; a row with no owner counts as
    // gone) becomes 'interrupted' with the error "the process running it
    // stopped". Returns the ids it closed. A row whose owner is alive (another
    // Kaarne process is still running it) is left alone.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> close_interrupted_jobs(
        Database& db, const std::function<bool(std::int64_t pid, std::int64_t start_token)>& owner_alive);

    // The CLI's reconcile of ONE row before its resume -- what
    // close_interrupted_jobs does at a server start, for a job whose process the CALLER has already proven gone
    // (pid + start token; the judgement is the caller's). 'running' -> 'interrupted' with `error`, the owner
    // cleared, only while the row is still 'running', still owned by exactly `owner` (a row another process
    // resumed in between is left alone) AND of `kind`, the one kind the calling front can itself resume (a row of
    // another kind is never written). false = the row was not in that state.
    [[nodiscard]] std::expected<bool, Error> interrupt_job_of_stopped_owner(Database& db, std::string_view job_id, std::string_view kind,
                                                                           const JobOwner& owner, std::string_view error);

    // The /api/events "job" family: rows whose updated_at second is in
    // (from, horizon], at most `page_rows`, in updated_at order:
    // (job_id, updated_at second, fingerprint = status|batches|warning_count).
    struct JobUpdateRow
    {
        std::string job_id;
        std::int64_t at_second = 0;
        std::string fingerprint;
    };
    [[nodiscard]] std::expected<void, Error> job_update_rows(
        Database& db, std::int64_t from, std::int64_t horizon, int page_rows, const std::function<void(const JobUpdateRow&)>& on_row);

    // ---- holds (read across processes) ------------------------------------------------
    //
    // The hold of record is the row: a runner job in a holding state holds
    // every repo in its repos_json, for every Kaarne process sharing this
    // database (TaskRegistry's in-memory hold only covers its own process).

    // The runner job holding `repo` (prepared, running, interrupted or failed
    // with `repo` in repos_json), oldest first; nullopt = none.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> find_job_holding_repo(Database& db, std::string_view repo);
    // A 'running' index or ingest task row of one of `repos` whose owner
    // `owner_alive` confirms: "<kind> run <id>"; nullopt = none.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> find_live_task_for_repos(
        Database& db, const std::vector<std::string>& repos, const std::function<bool(std::int64_t pid, std::int64_t start_token)>& owner_alive);

    // ---- runner rows -------------------------------------------------------------

    // INSERT a runner row at status 'dry_run'. `row.job_id`, kind, params_json
    // and created_by are taken; everything else starts empty.
    [[nodiscard]] std::expected<void, Error> insert_runner_job(Database& db, const JobRow& row);
    // A dry run's result: report_json, expected_count and repos written, the
    // status set to awaiting_confirmation. Only from dry_run or
    // awaiting_confirmation; false = the row is in another state (or absent).
    [[nodiscard]] std::expected<bool, Error> set_job_dry_run_result(
        Database& db, std::string_view job_id, std::string_view report_json, std::int64_t expected_count, const std::vector<std::string>& repos);
    // Compare-and-set: `to` only from one of `from`. Writes `error` (empty =
    // NULL), finished_at when `to` is final, and clears the owner when `to`
    // is not 'running'. false = the row was not in one of `from`.
    [[nodiscard]] std::expected<bool, Error> transition_job(
        Database& db, std::string_view job_id, const std::vector<std::string>& from, std::string_view to, std::string_view error = {});
    // prepared | interrupted | failed -> running, owned by `owner`
    // (started_at kept from the first start), error cleared.
    [[nodiscard]] std::expected<bool, Error> start_runner_job(Database& db, std::string_view job_id, const JobOwner& owner);
    [[nodiscard]] std::expected<void, Error> set_job_backup_path(Database& db, std::string_view job_id, std::string_view path);

    // ---- this process's own data root ---------------------------------
    //
    // A job row stores absolute paths (backup_path; the folders of params_json). On a COPY of a database they still
    // name the ORIGINAL data root, so they are never used for a delete, or taken as this root's own, unless they lie
    // in the data root of the database FILE this process has open.
    struct JobOwnRoot
    {
        std::string data_root;                   // the folder of the database file; "" = no file (in memory, a server backend)
        std::vector<std::string> backup_folders; // its backups folder (storage.backup.dir) and the default one, <data root>/backups
    };
    // The file behind this connection; "" = none (in memory, a server backend).
    [[nodiscard]] std::expected<std::string, Error> job_database_file(Database& db);
    // Reads config.json: call it OUTSIDE the write queue. An empty file = an empty JobOwnRoot: nothing is its own.
    [[nodiscard]] JobOwnRoot resolve_job_own_root(const std::string& database_file);
    // nullopt = `path` lies in one of own.backup_folders (both sides with every link resolved) and is no link itself;
    // otherwise one clause saying why it is not this data root's. What cannot be resolved is never its own.
    [[nodiscard]] std::optional<std::string> foreign_job_copy(const JobOwnRoot& own, const std::string& path);
    // nullopt = the job renames no Kaarne folder, or it is this data root's job. Otherwise one sentence: a move_root or
    // rename_workspace row (one with Kaarne-owned folders) that another data root prepared. The "dataRoot" key
    // JobRunner writes into the report of such a row says which root prepared it: this one, or one the job's own folders move to this one. A row
    // without it (an older build) must move only folders under THIS process's worktrees / build / cache / attachments root.
    [[nodiscard]] std::optional<std::string> foreign_folder_refusal(const JobRow& row, const JobOwnRoot& own);
    // A recorded copy a job found outside its own data root: report_json "foreignCopies" [{job, path, note}].
    struct JobForeignCopy
    {
        std::string job_id;
        std::string path;
        std::string note;
    };
    // Adds `copies` to the row's report "foreignCopies" (an entry already there is kept once), whatever the row's status.
    [[nodiscard]] std::expected<void, Error> add_job_foreign_copies(Database& db, std::string_view job_id, const std::vector<JobForeignCopy>& copies);

    // ---- the job-copy prune rule ---------------------------------------------
    //
    // Every writing job takes a verified copy of the whole database first. The rule:
    // when a job FINISHES (status done), the copies of the done jobs older than the newest `keep` (the finishing
    // job counts as one of them and is never listed) are deleted. A job that is not done -- failed, interrupted,
    // running, cancelled -- keeps its copy: it is what a resume or an undo of that job needs. The row keeps its
    // backup_path (where the copy was; the file is then gone), so the Jobs page and the CLI still say which copy
    // the job took. Only a file whose name a job copy has (kaarne.db.pre-job-*, kaarne-pre-*) AND that is this data
    // root's own (foreign_job_copy above) is ever deleted.
    inline constexpr int kJobBackupKeepDefault = 2;
    struct JobBackupCopy
    {
        std::string job_id;
        std::string path;
    };
    struct JobBackupPruned
    {
        std::string job_id;
        std::string path;
        std::uintmax_t bytes = 0; // the size the file had
        bool removed = false;     // false = nothing deleted; `note` says why (already gone, a name that is not a job copy, ...)
        bool foreign = false;     // left alone because it is not this data root's own
        std::string note;
    };
    // The copies the rule would delete now: done runner jobs with a recorded copy, newest first by finished_at,
    // the first `keep` kept (`protect_job_id` is one of them and never listed). keep < 1 = none (keep all).
    [[nodiscard]] std::expected<std::vector<JobBackupCopy>, Error> list_prunable_job_backups(
        Database& db, int keep, std::string_view protect_job_id = {});
    // Deletes those files (filesystem only, never the job table). Call it OUTSIDE the write queue: a copy is large.
    [[nodiscard]] std::vector<JobBackupPruned> remove_job_backup_copies(const std::vector<JobBackupCopy>& copies, const JobOwnRoot& own);
    // The cursor write that rides in the SAME transaction as the batch it
    // follows: phase / phase_cursor set, batches + 1, and when `finished`
    // the status 'done' with finished_at. Only on a 'running' row; false =
    // not running (the caller must roll its batch back).
    [[nodiscard]] std::expected<bool, Error> advance_job_cursor(
        Database& db, std::string_view job_id, std::string_view phase, std::string_view phase_cursor, bool finished);
    // Sets ONE top-level key of a 'running' row's report_json to
    // `value_json` (any JSON value), every other key kept; a report that is not a JSON object becomes {key: value}.
    // Called from a phase batch, so it rides in that batch's transaction and is rolled back with it -- what a job
    // records about what it really did (the dry-run report says what it would do). false = the row is not running;
    // unparsable `value_json` is an Error.
    [[nodiscard]] std::expected<bool, Error> set_job_report_section(Database& db, std::string_view job_id, std::string_view key,
                                                                    std::string_view value_json);

    // ---- the runner -----------------------------------------------------------------

    struct JobContext
    {
        std::string job_id;
        std::string params_json;
    };

    // What a dry run found: the report shown before Confirm, the count the
    // confirm must repeat, the repos the job will hold.
    struct JobDryRun
    {
        std::string report_json = "{}";
        std::int64_t expected_count = 0;
        std::vector<std::string> repos;
    };

    struct JobPhase
    {
        std::string name;
        // false = this phase writes nothing outside the job row (no backup is taken for it).
        bool writes = true;
        // ONE batch, called inside an open write transaction on the writer
        // connection, the cursor write of advance_job_cursor riding in the
        // same transaction. Returns the next cursor, or nullopt when the phase
        // is complete. A batch whose transaction did not commit runs again
        // from the same cursor, so it must give the same result from the same
        // (params, cursor) -- that, plus the cursor moving with the batch, is
        // what makes a phase safe to repeat.
        std::function<std::expected<std::optional<std::string>, Error>(Database&, const JobContext&, const std::string& cursor)> run_batch;
        // true = the batch opens its own
        // transactions (an index_file run -- transactions do not nest), so it
        // is called on the writer connection OUTSIDE any transaction, and the
        // cursor is written after it returns, in a transaction of its own. A
        // crash between the two runs the batch again from the same cursor, so
        // such a batch must be safe to repeat whole (a re-index is).
        bool own_transactions = false;
    };

    struct JobKind
    {
        std::string kind;
        // Read-only: writes nothing. Called on the writer connection (inside a WriteQueue job).
        std::function<std::expected<JobDryRun, Error>(Database&, const JobContext&)> dry_run;
        std::vector<JobPhase> phases;
        // true = a confirmed job stops at 'prepared' (holding its repos) until
        // resume -- the rename job's "prepare, change the disk, apply" shape.
        bool pause_after_prepare = false;
    };

    struct JobRunnerHooks
    {
        // Takes the in-memory hold on `repos` for `job_id`. nullopt = taken;
        // otherwise the id of what holds one of them (another job, or an index
        // run of that repo) and nothing was taken.
        std::function<std::optional<std::string>(const std::string& job_id, const std::vector<std::string>& repos)> hold;
        std::function<void(const std::string& job_id)> release;
        // The verified database copy taken before the first writing phase.
        // Returns its path, or "" when this database has no file copy (an
        // in-memory database, Postgres; the hook logs why). An Error fails
        // the job before anything is written.
        std::function<std::expected<std::string, Error>(const std::string& job_id)> backup;
        // How many finished jobs keep their database copy (the prune rule above). Empty = the config key
        // job_backup_keep (RootsConfig.hpp, default kJobBackupKeepDefault).
        std::function<int()> backup_keep;
        // The database file this process runs on (JobOwnRoot). Empty = the writer connection is asked (job_database_file).
        std::string database_file;
        JobOwner owner;
        std::function<void(std::string_view line)> log;
        // TEST SEAM: called before each batch; false = abandon the run right
        // there and write nothing more -- what a killed process leaves behind.
        std::function<bool(const std::string& job_id, const std::string& phase, const std::string& cursor)> before_batch;
    };

    // The answer of confirm / resume / cancel: `accepted` false with a
    // one-sentence `refusal`; `row` is the job as it stands after the call.
    struct JobAction
    {
        bool accepted = false;
        std::string refusal;
        JobRow row;
    };

    // Runs runner jobs one at a time, FIFO, on its own thread. Every database
    // access goes through `queue` (submit().get() from this thread or the
    // caller's -- never call these from the WriteQueue's writer thread, and
    // release the dispatch mutex around them).
    class JobRunner
    {
    public:
        JobRunner(WriteQueue& queue, JobRunnerHooks hooks);
        // Stops the thread: a job between two batches stops there and is left
        // 'interrupted' (resume continues it).
        ~JobRunner();
        JobRunner(const JobRunner&) = delete;
        JobRunner& operator=(const JobRunner&) = delete;

        // A kind with no name, no dry run, no phase, a phase without a batch
        // function, or a name already registered is refused.
        [[nodiscard]] std::expected<void, Error> register_kind(JobKind kind);
        [[nodiscard]] bool has_kind(std::string_view kind) const;

        // Inserts the row (dry_run) and runs the dry run: the row comes back
        // awaiting_confirmation, or failed with the dry run's error. An
        // unknown kind is an Error and writes nothing. `job_id` empty = a new
        // "job_<hex>" id.
        [[nodiscard]] std::expected<JobRow, Error> create(
            std::string_view kind, std::string_view params_json, std::string_view created_by, std::string job_id = {});

        // The reclaim protocol: the dry run is run again; a count that differs
        // from `expected_count` refuses, and the row keeps the NEW report and
        // count (confirm again with that count). Then the repos are held (a
        // repo held by something else refuses, naming it) and the row moves to
        // prepared; unless the kind pauses there, the run is queued. A job another data root prepared is refused when
        // it would rename folders (foreign_folder_refusal) -- here and in resume.
        [[nodiscard]] std::expected<JobAction, Error> confirm(std::string_view job_id, std::int64_t expected_count);
        // prepared | interrupted | failed: the hold re-taken (refused if
        // another holder has it) and the run queued; it continues at the
        // recorded phase and cursor.
        [[nodiscard]] std::expected<JobAction, Error> resume(std::string_view job_id);
        // dry_run | awaiting_confirmation | prepared, or interrupted / failed
        // before any batch committed: cancelled, the hold released. running:
        // the run stops before its next batch and the row reads interrupted
        // (resume continues it). Anything else (or a job with committed
        // batches) is refused.
        [[nodiscard]] std::expected<JobAction, Error> cancel(std::string_view job_id);

        // Boot: re-takes the hold of every runner row in a holding state
        // (after close_interrupted_jobs). Rows of an unknown kind hold too.
        // Returns how many holds were taken.
        [[nodiscard]] std::expected<int, Error> restore_holds();

        // Tests: blocks until no run is queued or running, or the timeout.
        [[nodiscard]] bool wait_idle(std::chrono::milliseconds timeout);
        [[nodiscard]] bool is_active(std::string_view job_id) const;

    private:
        void worker(std::stop_token stop);
        void run_job(const std::string& job_id, std::stop_token shutdown);
        [[nodiscard]] int backup_keep() const;
        // An Error = the database file could not be read: what would rename or delete then does nothing.
        [[nodiscard]] std::expected<JobOwnRoot, Error> own_root();
        // What a dry run says: the job's own recorded copy, and the copies its end would prune, that are not this data root's.
        [[nodiscard]] std::vector<JobForeignCopy> foreign_copies_of(const JobRow& row, const JobOwnRoot& own);
        void prune_finished_job_copies(const std::string& finished_job_id);
        void enqueue(const std::string& job_id);
        void log(std::string_view line) const;

        WriteQueue& queue_;
        JobRunnerHooks hooks_;
        std::map<std::string, JobKind, std::less<>> kinds_; // set before use; guarded by mutex_
        mutable std::mutex mutex_;
        std::condition_variable_any cv_;
        std::condition_variable_any idle_cv_;
        std::deque<std::string> pending_;
        std::string active_;
        std::stop_source active_stop_; // a cancel of the active job
        std::jthread thread_;          // last: started after every other member exists
    };
} // namespace kaarne::Storage
