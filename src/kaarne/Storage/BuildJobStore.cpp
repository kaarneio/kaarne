// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/BuildJobStore.hpp"

#include "kaarne/LogPath.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp" // kill_descendant_tree -- see stop_build_job_by_pid's own header comment (BuildJobStore.hpp) on why this one narrow Orchestrator:: dependency is a deliberate, pre-established exception (AgentSessionStore.cpp's own identical comment)
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Utf8Path.hpp"

#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Platform/ProcessTable.hpp" // the OS half of the stop/reconcile paths below

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        // Same small per-file helpers every other store in this directory
        // duplicates rather than shares (WorkClaimStore.cpp/
        // SessionReportStore.cpp's own identical copies, and their own
        // comment on why).
        [[nodiscard]] std::expected<void, Error> bind_text_or_null(Statement& stmt, int index, std::string_view value)
        {
            if (value.empty())
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, value);
        }

        [[nodiscard]] std::expected<void, Error> bind_int_or_null(Statement& stmt, int index, const std::optional<std::int64_t>& value)
        {
            if (!value)
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, *value);
        }

        // stop_build_job_by_pid/reconcile_build_jobs_
        // at_startup's own distinct trail. Same fopen/fprintf/fclose shape
        // as AgentSessionStore.cpp's write_stop_by_pid_log/Database.cpp's
        // write_database_close_log/WriteQueue.cpp's write_queue_log --
        // deliberately duplicated, not shared, per those files' own
        // established "Storage:: must not depend on Mcp::write_lifecycle_
        // log" precedent.
        void write_build_job_pid_log(std::string_view line)
        {
            kaarne::append_server_log_line(line);
        }

        // stop_build_job_by_pid's before-terminate test seam (header comment).
        std::mutex& stop_build_job_by_pid_before_terminate_hook_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        StopBuildJobByPidBeforeTerminateHook& stop_build_job_by_pid_before_terminate_hook()
        {
            static StopBuildJobByPidBeforeTerminateHook hook;
            return hook;
        }

        void run_stop_build_job_by_pid_before_terminate_hook(std::int64_t pid)
        {
            StopBuildJobByPidBeforeTerminateHook hook;
            {
                const std::lock_guard lock(stop_build_job_by_pid_before_terminate_hook_mutex());
                hook = stop_build_job_by_pid_before_terminate_hook();
            }
            if (hook)
            {
                hook(pid);
            }
        }

        constexpr std::string_view kBuildJobSelect =
            "SELECT job_id, session_id, origin_kind, origin_id, repo_id, working_dir, runner, action, system, "
            "targets_json, head_sha, status, os_pid, image_path, log_path, queued_at, started_at, finished_at, "
            "exit_code, summary_json, verdict, attempt_of, canary_baseline_json, canary_result FROM build_job ";

        [[nodiscard]] BuildJobRow row_from_statement(Statement& stmt)
        {
            BuildJobRow row;
            row.job_id = stmt.column_text(0);
            row.session_id = stmt.column_text(1);
            row.origin_kind = stmt.column_text(2);
            row.origin_id = stmt.column_text(3);
            if (!stmt.column_is_null(4))
            {
                row.repo_id = stmt.column_int64(4);
            }
            row.working_dir = stmt.column_text(5);
            row.runner = stmt.column_text(6);
            row.action = stmt.column_text(7);
            row.system = stmt.column_text(8);
            row.targets_json = stmt.column_text(9);
            row.head_sha = stmt.column_text(10);
            row.status = stmt.column_text(11);
            if (!stmt.column_is_null(12))
            {
                row.os_pid = stmt.column_int64(12);
            }
            row.image_path = stmt.column_text(13);
            row.log_path = stmt.column_text(14);
            row.queued_at = stmt.column_text(15);
            row.started_at = stmt.column_text(16);
            row.finished_at = stmt.column_text(17);
            if (!stmt.column_is_null(18))
            {
                row.exit_code = static_cast<int>(stmt.column_int64(18));
            }
            row.summary_json = stmt.column_text(19);
            row.verdict = stmt.column_text(20);
            row.attempt_of = stmt.column_text(21);
            row.canary_baseline_json = stmt.column_text(22);
            row.canary_result = stmt.column_text(23);
            return row;
        }
    } // namespace

    std::expected<std::string, Error> create_build_job(Database& db, const BuildJobDraft& draft)
    {
        if (draft.working_dir.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_build_job: `working_dir` is required"});
        }
        if (draft.action.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_build_job: `action` is required"});
        }

        auto insert = Statement::create(
            db, "INSERT INTO build_job (session_id, origin_kind, origin_id, repo_id, working_dir, runner, action, system, "
                          "targets_json, head_sha, attempt_of, status, queued_at) "
                          "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, 'queued', {NOW_ISO}) "
                          "RETURNING job_id");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = bind_text_or_null(*insert, 1, draft.session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 2, draft.origin_kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 3, draft.origin_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 4, draft.repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, draft.working_dir); !r)
        {
            return std::unexpected(r.error());
        }
        const std::string runner = draft.runner.empty() ? std::string("local") : draft.runner;
        if (auto r = insert->bind(6, runner); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(7, draft.action); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 8, draft.system); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 9, draft.targets_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 10, draft.head_sha); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 11, draft.attempt_of); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = insert->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::unexpected(Error{.code = 0, .message = "create_build_job: INSERT ... RETURNING produced no row"});
        }
        return insert->column_text(0);
    }

    std::expected<bool, Error> start_build_job_running(
        Database& db, std::string_view job_id, std::optional<std::int64_t> os_pid, std::string_view image_path, std::string_view log_path)
    {
        // Only a 'queued' row
        // starts -- a row a canceller already closed is never resurrected.
        auto update = Statement::create(
            db, "UPDATE build_job SET status = 'running', started_at = {NOW_ISO}, "
                          "os_pid = ?2, image_path = ?3, log_path = ?4 WHERE job_id = ?1 AND status = 'queued'");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, job_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*update, 2, os_pid); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*update, 3, image_path); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*update, 4, log_path); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<bool, Error> set_build_job_running_process(
        Database& db, std::string_view job_id, std::optional<std::int64_t> os_pid, std::string_view image_path)
    {
        auto update = Statement::create(
            db, "UPDATE build_job SET os_pid = ?2, image_path = ?3 WHERE job_id = ?1 AND status = 'running'");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, job_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*update, 2, os_pid); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*update, 3, image_path); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        // Same "0 rows = false" discipline as AgentPermissionRequestStore's
        // decide_permission_request.
        return db.changes() > 0;
    }

    std::expected<void, Error> finish_build_job(
        Database& db, std::string_view job_id, std::string_view status, std::optional<int> exit_code, std::string_view summary_json)
    {
        if (status != "succeeded" && status != "failed" && status != "cancelled" && status != "orphaned")
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "finish_build_job: `status` must be one of succeeded|failed|cancelled|orphaned, got \"" + std::string(status) + "\"",
            });
        }

        auto update = Statement::create(
            db, "UPDATE build_job SET status = ?2, finished_at = {NOW_ISO}, "
                          "exit_code = ?3, summary_json = ?4 WHERE job_id = ?1");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, job_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, status); !r)
        {
            return std::unexpected(r.error());
        }
        if (exit_code)
        {
            if (auto r = update->bind(3, static_cast<std::int64_t>(*exit_code)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else
        {
            if (auto r = update->bind_null(3); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = bind_text_or_null(*update, 4, summary_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> set_build_job_verdict(Database& db, std::string_view job_id, std::string_view verdict)
    {
        auto update = Statement::create(db, "UPDATE build_job SET verdict = ?2 WHERE job_id = ?1");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, job_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*update, 2, verdict); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> set_build_job_canary_baseline(Database& db, std::string_view job_id, std::string_view canary_baseline_json)
    {
        auto update = Statement::create(db, "UPDATE build_job SET canary_baseline_json = ?2 WHERE job_id = ?1");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, job_id); !r)
        {
            return std::unexpected(r.error());
        }
        // NOT NULL DEFAULT '' (kSchemaDdl's own comment on this column) --
        // deliberately `bind`, never bind_text_or_null: an empty value here
        // must round-trip as the column's own '' default, never NULL (a
        // STRICT table still enforces a NOT NULL column's own constraint
        // regardless of STRICT's type-affinity behavior).
        if (auto r = update->bind(2, canary_baseline_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> set_build_job_canary_result(Database& db, std::string_view job_id, std::string_view canary_result)
    {
        auto update = Statement::create(db, "UPDATE build_job SET canary_result = ?2 WHERE job_id = ?1");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, job_id); !r)
        {
            return std::unexpected(r.error());
        }
        // Same "always bind, never NULL" stance as set_build_job_canary_
        // baseline above -- see that function's own comment.
        if (auto r = update->bind(2, canary_result); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> mark_build_job_orphaned_alive(Database& db, std::string_view job_id)
    {
        // status only -- see this function's own header comment
        // (BuildJobStore.hpp) for why finished_at/exit_code/summary_json
        // are deliberately left untouched.
        auto update = Statement::create(db, "UPDATE build_job SET status = 'orphaned-alive' WHERE job_id = ?1");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, job_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::optional<BuildJobRow>, Error> get_build_job(Database& db, std::string_view job_id)
    {
        auto stmt = Statement::create(db, std::string(kBuildJobSelect) + "WHERE job_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, job_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<BuildJobRow>{};
        }
        return std::optional<BuildJobRow>{row_from_statement(*stmt)};
    }

    std::expected<std::vector<BuildJobRow>, Error> list_build_jobs_for_session(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(db, std::string(kBuildJobSelect) + "WHERE session_id = ? ORDER BY queued_at DESC, {SEQ} DESC");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<BuildJobRow> out;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }

    std::expected<std::vector<BuildJobRow>, Error> list_build_jobs(
        Database& db, const std::optional<std::string>& session_id, const std::optional<std::string>& working_dir, std::int64_t limit)
    {
        // TWO phases in one
        // statement. The inner SELECT picks the newest `limit` rows by
        // (queued_at, {SEQ}) only; the outer one reads the full rows for
        // exactly those. A flat `SELECT <24 columns> ... ORDER BY queued_at
        // DESC, {SEQ} DESC LIMIT ?` has no index for its order (the index
        // waits for a schema step), so SQLite would scan the whole table and
        // push EVERY row's 24 columns into the sorter -- summary_json and
        // canary_baseline_json included, i.e. every row's overflow pages --
        // to keep 60. The inner SELECT names no
        // wide column: on SQLite the unfiltered and session forms are
        // answered from build_job_session_idx (session_id, queued_at, rowid
        // -- covering), and the working_dir form scans only each row's local
        // payload (working_dir and queued_at come before the wide columns),
        // never an overflow chain. Same rows, same order (the outer ORDER BY
        // is the same total order), same binds in the same order (all in
        // the inner SELECT). No schema change. {SEQ} is rowid / Postgres seq.
        std::string sql(kBuildJobSelect);
        sql += "WHERE {SEQ} IN (SELECT {SEQ} FROM build_job ";
        if (session_id || working_dir)
        {
            sql += "WHERE ";
            if (session_id)
            {
                sql += "session_id = ?";
            }
            if (working_dir)
            {
                if (session_id)
                {
                    sql += " AND ";
                }
                sql += "working_dir = ?";
            }
            sql += " ";
        }
        sql += "ORDER BY queued_at DESC, {SEQ} DESC LIMIT ?) ORDER BY queued_at DESC, {SEQ} DESC";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (session_id)
        {
            if (auto r = stmt->bind(index++, *session_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (working_dir)
        {
            if (auto r = stmt->bind(index++, *working_dir); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(index++, limit); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<BuildJobRow> out;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }

    std::expected<std::unordered_map<std::string, BuildJobRow>, Error> list_latest_build_job_per_session(
        Database& db, const std::vector<std::string>& session_ids)
    {
        std::unordered_map<std::string, BuildJobRow> out;
        if (session_ids.empty())
        {
            return out;
        }

        std::string placeholders;
        for (std::size_t i = 0; i < session_ids.size(); ++i)
        {
            if (i != 0)
            {
                placeholders += ",";
            }
            placeholders += "?";
        }
        // ROW_NUMBER() OVER (PARTITION BY ...) -- the same window-function
        // shape WorkStore.cpp's own ancestry query already relies on in
        // this codebase; `rn = 1` keeps exactly the newest row per
        // session_id (queued_at DESC, {SEQ} DESC tiebreak, matching every
        // other ORDER BY in this file). The outer SELECT's own column list
        // must stay in row_from_statement's own expected order.
        const std::string sql = "WITH ranked AS (SELECT job_id, session_id, origin_kind, origin_id, repo_id, working_dir, runner, "
                                 "action, system, targets_json, head_sha, status, os_pid, image_path, log_path, queued_at, started_at, "
                                 "finished_at, exit_code, summary_json, verdict, attempt_of, canary_baseline_json, canary_result, "
                                 "ROW_NUMBER() OVER (PARTITION BY session_id ORDER BY queued_at DESC, {SEQ} DESC) AS rn "
                                 "FROM build_job WHERE session_id IN (" +
                                 placeholders +
                                 ")) "
                                 "SELECT job_id, session_id, origin_kind, origin_id, repo_id, working_dir, runner, action, system, "
                                 "targets_json, head_sha, status, os_pid, image_path, log_path, queued_at, started_at, finished_at, "
                                 "exit_code, summary_json, verdict, attempt_of, canary_baseline_json, canary_result FROM ranked WHERE rn = 1";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        for (std::size_t i = 0; i < session_ids.size(); ++i)
        {
            if (auto r = stmt->bind(static_cast<int>(i + 1), session_ids[i]); !r)
            {
                return std::unexpected(r.error());
            }
        }
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            BuildJobRow built = row_from_statement(*stmt);
            const std::string session_id_key = built.session_id;
            out.emplace(session_id_key, std::move(built));
        }
        return out;
    }

    std::expected<std::vector<BuildJobRow>, Error> list_active_build_jobs_for_session(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(
            db, std::string(kBuildJobSelect) +
                             "WHERE session_id = ? AND status IN ('queued', 'running') ORDER BY queued_at DESC, {SEQ} DESC");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<BuildJobRow> out;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }

    std::expected<std::vector<BuildJobRow>, Error> list_queued_build_jobs(Database& db)
    {
        auto stmt = Statement::create(db, std::string(kBuildJobSelect) + "WHERE status = 'queued' ORDER BY queued_at ASC, {SEQ} ASC");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<BuildJobRow> out;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }

    std::expected<std::vector<BuildJobRow>, Error> list_running_build_jobs(Database& db)
    {
        auto stmt = Statement::create(db, std::string(kBuildJobSelect) + "WHERE status = 'running' ORDER BY started_at ASC, {SEQ} ASC");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<BuildJobRow> out;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }

    std::expected<std::optional<double>, Error> median_build_job_duration_sec(
        Database& db, std::string_view action, std::optional<std::int64_t> repo_id, int limit)
    {
        // (julianday(b) - julianday(a)) * 86400 -- the same day-count-to-
        // seconds conversion this codebase already leans on SQLite's own
        // date functions for elsewhere, never a C++-side timestamp parse
        // of the 'YYYY-MM-DDTHH:MM:SS.fffZ' strings this table stores.
        std::string sql =
            "SELECT (julianday(finished_at) - julianday(started_at)) * 86400.0 FROM build_job "
            "WHERE action = ? AND status IN ('succeeded', 'failed') "
            "AND started_at IS NOT NULL AND started_at <> '' AND finished_at IS NOT NULL AND finished_at <> '' ";
        sql += repo_id.has_value() ? "AND repo_id = ? " : "AND repo_id IS NULL ";
        sql += "ORDER BY finished_at DESC LIMIT ?";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (auto r = stmt->bind(index++, action); !r)
        {
            return std::unexpected(r.error());
        }
        if (repo_id.has_value())
        {
            if (auto r = stmt->bind(index++, *repo_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(index++, static_cast<std::int64_t>(limit)); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<double> durations;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            durations.push_back(stmt->column_double(0));
        }
        if (durations.empty())
        {
            return std::optional<double>{};
        }
        // Plain median -- an even count averages its two middle elements,
        // matching every other "median" this codebase's own comments
        // describe. Small N (`limit`
        // defaults to 20) so a full sort here is never a real cost.
        std::sort(durations.begin(), durations.end());
        const std::size_t mid = durations.size() / 2;
        const double median = (durations.size() % 2 == 0) ? (durations[mid - 1] + durations[mid]) / 2.0 : durations[mid];
        return std::optional<double>{median};
    }

    void set_stop_build_job_by_pid_before_terminate_hook_for_testing(StopBuildJobByPidBeforeTerminateHook hook)
    {
        const std::lock_guard lock(stop_build_job_by_pid_before_terminate_hook_mutex());
        stop_build_job_by_pid_before_terminate_hook() = std::move(hook);
    }

    std::expected<void, Error> stop_build_job_by_pid(Database& db, std::string_view job_id)
    {
        auto job = get_build_job(db, job_id);
        if (!job)
        {
            return std::unexpected(job.error());
        }
        if (!job->has_value())
        {
            return std::unexpected(Error{.code = 0, .message = "stop_build_job_by_pid: no such build job `" + std::string(job_id) + "`"});
        }
        const BuildJobRow& row = job->value();

        if (row.status != "queued" && row.status != "running")
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "stop_build_job_by_pid: build job `" + std::string(job_id) + "` is already " + row.status + " -- nothing to stop"});
        }
        if (!row.os_pid)
        {
            // A 'queued' row that never got as far as start_build_job_
            // running (or a genuinely unrecorded pid) has no process to
            // guard-check against at all -- cancel it directly, same
            // "nothing to kill, just close the row out" tier
            // reconcile_build_jobs_at_startup's own 'queued' handling
            // uses.
            return finish_build_job(db, job_id, "cancelled", std::nullopt, "");
        }
        const std::int64_t pid = *row.os_pid;

        // Off Windows a kill by a recorded pid needs pid + start token + exe (the
        // rule for the POSIX backend from day one). build_job records no start token (only os_pid + image_path),
        // so there is nothing to prove the identity against: refused, never guessed -- the row stays as it is and
        // the caller reports the refusal. (A build_job.start_token column would lift this.)
        // Windows keeps its long-standing image-only guard below, unchanged.
        if (std::string_view(Platform::platform_name()) != "windows")
        {
            write_build_job_pid_log(
                "stop_build_job_by_pid: job=" + std::string(job_id) + " pid=" + std::to_string(pid) +
                " image=<unchecked> result=refused-no-recorded-start-token");
            return std::unexpected(Error{
                .code = 0,
                .message = "stop_build_job_by_pid: refusing to kill pid " + std::to_string(pid) + " (job `" + std::string(job_id) +
                           "`) -- no start token is recorded for a build job on this platform, so its identity cannot be proven "
                           "(pid-reuse guard)"});
        }

        // Windows: exactly the old sequence on Platform::ProcessHandle -- OpenProcess(QUERY_LIMITED | TERMINATE |
        // SYNCHRONIZE), QueryFullProcessImageNameW, TerminateProcess, the same waits, logs and error texts.
        auto opened = Platform::ProcessHandle::open_for_stop(pid);
        if (!opened)
        {
            const long long open_error = opened.error().os_error;
            if (opened.error().no_such_process && !Platform::process_listed(pid))
            {
                write_build_job_pid_log(
                    "stop_build_job_by_pid: job=" + std::string(job_id) + " pid=" + std::to_string(pid) +
                    " image=<unavailable> result=already-exited-image-unavailable open-error=" + std::to_string(open_error));
                return finish_build_job(db, job_id, "cancelled", std::nullopt, "");
            }
            write_build_job_pid_log(
                "stop_build_job_by_pid: job=" + std::string(job_id) + " pid=" + std::to_string(pid) +
                " image=<unavailable> result=refused-open-process-failed error=" + std::to_string(open_error));
            return std::unexpected(Error{
                .code = 0,
                .message = "stop_build_job_by_pid: " + std::string(Platform::ProcessHandle::open_api_name()) + " failed for pid " +
                           std::to_string(pid) + " (job `" + std::string(job_id) + "`), error " + std::to_string(open_error) +
                           " -- refusing to act without confirming process identity"});
        }
        Platform::ProcessHandle& process = *opened;

        const auto image = process.image_path();
        if (!image)
        {
            const long long query_error = image.error().os_error;
            if (const auto confirmed_by = process.exited_confirmed_by())
            {
                write_build_job_pid_log(
                    "stop_build_job_by_pid: job=" + std::string(job_id) + " pid=" + std::to_string(pid) +
                    " image=<unavailable> result=already-exited-image-unavailable query-error=" + std::to_string(query_error) +
                    " confirmed-by=" + *confirmed_by);
                return finish_build_job(db, job_id, "cancelled", std::nullopt, "");
            }
            write_build_job_pid_log(
                "stop_build_job_by_pid: job=" + std::string(job_id) + " pid=" + std::to_string(pid) +
                " image=<unavailable> result=refused-query-image-failed error=" + std::to_string(query_error));
            return std::unexpected(Error{
                .code = 0,
                .message = "stop_build_job_by_pid: " + std::string(Platform::ProcessHandle::image_api_name()) + " failed for pid " +
                           std::to_string(pid) + " (job `" + std::string(job_id) + "`), error " + std::to_string(query_error)});
        }
        const std::string& actual_image_utf8 = *image;

        // THE pid-reuse guard (BuildJobStore.hpp's own header comment on
        // this function) -- row.os_pid alone is never trusted to still
        // name the process it was recorded for; only a live, freshly-
        // queried image-path match earns the kill below.
        if (row.image_path.empty() || !Platform::same_image_path(actual_image_utf8, row.image_path))
        {
            write_build_job_pid_log(
                "stop_build_job_by_pid: job=" + std::string(job_id) + " pid=" + std::to_string(pid) + " image=" + actual_image_utf8 +
                " result=refused-image-mismatch expected=" + row.image_path);
            return std::unexpected(Error{
                .code = 0,
                .message = "stop_build_job_by_pid: refusing to kill pid " + std::to_string(pid) + " (job `" + std::string(job_id) +
                           "`) -- image path mismatch: expected `" + row.image_path + "`, actual `" + actual_image_utf8 +
                           "` (pid-reuse guard)"});
        }

        // Descendants first (cmd -> ninja -> cl grandchildren) -- exactly
        // AgentProcess::kill()'s own reasoning (ProcessSupervisor.cpp),
        // and Storage::stop_by_pid's own identical pre-pass
        // (AgentSessionStore.cpp). The pinned process
        // (already open, already image-verified) is kill_descendant_tree's
        // own root-identity anchor.
        kaarne::Orchestrator::kill_descendant_tree(
            pid, /*settle_budget=*/std::chrono::milliseconds(0), /*deadline=*/std::chrono::milliseconds(15000),
            /*skip_settle_if_confirmed_clean_immediately=*/false, process.kill_tree_anchor());

        run_stop_build_job_by_pid_before_terminate_hook(pid); // test seam only; unset in production
        const auto terminated = process.terminate();
        bool exited_after_access_denied = false;
        auto wait_result = Platform::ProcessHandle::WaitResult::failed;
        if (terminated.ok)
        {
            wait_result = process.wait_exit(std::chrono::milliseconds(5000));
        }
        else if (terminated.access_denied)
        {
            wait_result = process.wait_exit(std::chrono::milliseconds(5000));
            exited_after_access_denied = (wait_result == Platform::ProcessHandle::WaitResult::exited);
        }

        // The settle window -- for a grandchild that
        // hasn't spawned yet at the pre-pass's own snapshot time under
        // real CPU pressure. Same 3000ms tier stop_by_pid's own last-
        // resort path uses.
        kaarne::Orchestrator::kill_descendant_tree(
            pid, std::chrono::milliseconds(3000), /*deadline=*/std::chrono::milliseconds(15000),
            /*skip_settle_if_confirmed_clean_immediately=*/false, process.kill_tree_anchor());

        if (!terminated.ok && !exited_after_access_denied)
        {
            write_build_job_pid_log(
                "stop_build_job_by_pid: job=" + std::string(job_id) + " pid=" + std::to_string(pid) + " image=" + actual_image_utf8 +
                " result=terminate-failed error=" + std::to_string(terminated.os_error));
            return std::unexpected(Error{
                .code = 0,
                .message = "stop_build_job_by_pid: " + std::string(Platform::ProcessHandle::terminate_api_name()) + " failed for pid " +
                           std::to_string(pid) + " (job `" + std::string(job_id) + "`), error " + std::to_string(terminated.os_error)});
        }

        write_build_job_pid_log(
            "stop_build_job_by_pid: job=" + std::string(job_id) + " pid=" + std::to_string(pid) + " image=" + actual_image_utf8 +
            " result=" +
            (terminated.ok ? (wait_result == Platform::ProcessHandle::WaitResult::exited ? "killed" : "killed-wait-timeout")
                           : "killed-access-denied-confirmed-exited"));

        return finish_build_job(db, job_id, "cancelled", std::nullopt, "");
    }

    std::expected<std::vector<std::string>, Error> reconcile_build_jobs_at_startup(Database& db)
    {
        auto stmt = Statement::create(db, std::string(kBuildJobSelect) + "WHERE status = 'running'");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<BuildJobRow> running_rows;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            running_rows.push_back(row_from_statement(*stmt));
        }

        std::vector<std::string> orphaned;
        for (const auto& row : running_rows)
        {
            bool is_orphaned = true;
            // On Platform::ProcessTable -- Windows: the same Toolhelp listing, then a
            // query-only OpenProcess + QueryFullProcessImageNameW (never PROCESS_TERMINATE: this pass classifies,
            // it never kills); POSIX: /proc (every running row used to be marked orphaned there).
            if (row.os_pid.has_value() && Platform::process_listed(*row.os_pid))
            {
                // Alive -- still need the image-path check before trusting
                // this pid still names OUR process (see this function's own
                // header comment, BuildJobStore.hpp, on the PID-reuse
                // hazard). A query that fails (a permissions boundary, a
                // since-exited pid) leaves is_orphaned at its conservative
                // default (true) -- this pass never guesses "probably still
                // ours" on doubt, only on a POSITIVE image match.
                const std::string actual_image = Platform::process_image_path(*row.os_pid);
                if (!actual_image.empty() && !row.image_path.empty() && Platform::same_image_path(actual_image, row.image_path))
                {
                    // Alive AND correctly-imaged -- NEVER killed, but
                    // reclassified to 'orphaned-alive' below rather than
                    // left 'running'.
                    is_orphaned = false;
                }
            }
            if (is_orphaned)
            {
                if (auto finished = finish_build_job(db, row.job_id, "orphaned", std::nullopt, ""); !finished)
                {
                    return std::unexpected(finished.error());
                }
                write_build_job_pid_log(
                    "reconcile_build_jobs_at_startup: job=" + row.job_id + " pid=" +
                    (row.os_pid.has_value() ? std::to_string(*row.os_pid) : std::string("<none>")) + " result=orphaned");
                orphaned.push_back(row.job_id);
            }
            else
            {
                // alive AND correctly-imaged: NEVER killed (no handle
                // with PROCESS_TERMINATE was ever opened above, only
                // PROCESS_QUERY_LIMITED_INFORMATION), but this new kaarned
                // lifetime has no reader thread for it either -- see this
                // function's own header comment (BuildJobStore.hpp) for the
                // full resolution. mark_build_job_orphaned_alive writes
                // status only; NOT counted in the `orphaned` return vector
                // (see reconcile_build_jobs_at_startup's own header comment
                // on why that vector stays strictly 'orphaned').
                if (auto marked = mark_build_job_orphaned_alive(db, row.job_id); !marked)
                {
                    return std::unexpected(marked.error());
                }
                write_build_job_pid_log(
                    "reconcile_build_jobs_at_startup: job=" + row.job_id + " pid=" +
                    (row.os_pid.has_value() ? std::to_string(*row.os_pid) : std::string("<none>")) + " result=orphaned-alive");
            }
        }
        // 'queued' rows: deliberately untouched -- see this function's own
        // header comment (BuildJobStore.hpp) for why, and the TODO it
        // leaves for the real queue/scheduler.
        return orphaned;
    }
} // namespace kaarne::Storage
