// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/JobStore.hpp"

#include "kaarne/Orchestrator/RootsConfig.hpp" // resolve_job_backup_keep -- the prune rule's config key; resolve_backup_settings
#include "kaarne/Orchestrator/WaitAttachments.hpp" // wait_attachments_root -- one of the four roots a job renames folders under
#include "kaarne/Orchestrator/Worktree.hpp"        // the other three
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Storage/MoveRoot.hpp"
#include "kaarne/Storage/NameOps.hpp"
#include "kaarne/Storage/RepoStore.hpp" // rebase_path_prefix
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WriteQueue.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <random>
#include <sstream>
#include <utility>
#include <variant>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] Error store_error(std::string message)
        {
            return Error{.code = 0, .message = std::move(message)};
        }

        // Steps a statement to completion and counts the rows it produced (an
        // UPDATE/DELETE ... RETURNING counts the rows it touched).
        [[nodiscard]] std::expected<int, Error> step_count(Statement& stmt)
        {
            int count = 0;
            while (true)
            {
                auto row = stmt.step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return count;
                }
                ++count;
            }
        }

        // Binds every value in order: ?1, ?2, ... A nullopt string binds NULL.
        using BindValue = std::variant<std::string, std::int64_t, std::nullptr_t>;
        [[nodiscard]] std::expected<Statement, Error> prepare(Database& db, std::string_view sql, const std::vector<BindValue>& values)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            int index = 1;
            for (const auto& value : values)
            {
                std::expected<void, Error> bound;
                if (const auto* text = std::get_if<std::string>(&value))
                {
                    bound = stmt->bind(index, std::string_view(*text));
                }
                else if (const auto* number = std::get_if<std::int64_t>(&value))
                {
                    bound = stmt->bind(index, *number);
                }
                else
                {
                    bound = stmt->bind_null(index);
                }
                if (!bound)
                {
                    return std::unexpected(bound.error());
                }
                ++index;
            }
            return stmt;
        }

        [[nodiscard]] BindValue text_or_null(std::string_view text)
        {
            return text.empty() ? BindValue{nullptr} : BindValue{std::string(text)};
        }

        [[nodiscard]] std::string repos_to_json(const std::vector<std::string>& repos)
        {
            return nlohmann::json(repos).dump();
        }

        [[nodiscard]] std::vector<std::string> repos_from_json(const std::string& text)
        {
            std::vector<std::string> repos;
            auto parsed = nlohmann::json::parse(text, nullptr, false);
            if (parsed.is_array())
            {
                for (const auto& item : parsed)
                {
                    if (item.is_string())
                    {
                        repos.push_back(item.get<std::string>());
                    }
                }
            }
            return repos;
        }

        constexpr std::string_view kJobSelect =
            "SELECT job_id, kind, source, status, description, repos_json, params_json, report_json, expected_count, phase, "
            "phase_cursor, batches, backup_path, created_by, created_at, started_at, finished_at, updated_at, warning_count, "
            "error_count, error, owner_pid, owner_start_token FROM job ";

        [[nodiscard]] std::string text_column(const Statement& stmt, int index)
        {
            return stmt.column_is_null(index) ? std::string{} : stmt.column_text(index);
        }

        [[nodiscard]] std::optional<std::int64_t> int_column(const Statement& stmt, int index)
        {
            return stmt.column_is_null(index) ? std::nullopt : std::optional<std::int64_t>(stmt.column_int64(index));
        }

        [[nodiscard]] JobRow row_from_statement(const Statement& stmt)
        {
            JobRow row;
            row.job_id = stmt.column_text(0);
            row.kind = stmt.column_text(1);
            row.source = stmt.column_text(2);
            row.status = stmt.column_text(3);
            row.description = text_column(stmt, 4);
            row.repos = repos_from_json(text_column(stmt, 5));
            row.params_json = text_column(stmt, 6);
            row.report_json = text_column(stmt, 7);
            row.expected_count = int_column(stmt, 8);
            row.phase = text_column(stmt, 9);
            row.phase_cursor = text_column(stmt, 10);
            row.batches = stmt.column_int64(11);
            row.backup_path = text_column(stmt, 12);
            row.created_by = text_column(stmt, 13);
            row.created_at = text_column(stmt, 14);
            row.started_at = text_column(stmt, 15);
            row.finished_at = text_column(stmt, 16);
            row.updated_at = text_column(stmt, 17);
            row.warning_count = stmt.column_int64(18);
            row.error_count = stmt.column_int64(19);
            row.error = text_column(stmt, 20);
            row.owner_pid = int_column(stmt, 21);
            row.owner_start_token = int_column(stmt, 22);
            return row;
        }

        [[nodiscard]] std::string new_job_id()
        {
            static thread_local std::mt19937_64 rng{std::random_device{}()};
            std::uniform_int_distribution<std::uint64_t> dist;
            std::ostringstream out;
            out << "job_" << std::hex << dist(rng) << dist(rng);
            return out.str();
        }

        // A final status of a runner row: finished_at is stamped.
        [[nodiscard]] bool runner_status_stamps_finish(std::string_view status)
        {
            return status == "done" || status == "undone" || status == "cancelled" || status == "failed";
        }

        [[nodiscard]] std::string in_list(int first_index, std::size_t count)
        {
            std::string list = "(";
            for (std::size_t i = 0; i < count; ++i)
            {
                list += (i == 0 ? "?" : ", ?") + std::to_string(first_index + static_cast<int>(i));
            }
            return list + ")";
        }

        [[nodiscard]] std::vector<std::string> cut(const std::vector<std::string>& samples)
        {
            return std::vector<std::string>(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(std::min(samples.size(), kJobSampleLimit)));
        }

        // ---- own data root ---------------------------------------

        constexpr const char* kDataRootKey = "dataRoot";
        constexpr const char* kForeignCopiesKey = "foreignCopies";

        // Every link resolved, '/', no trailing separator, in this platform's comparison form; "" = not resolvable.
        [[nodiscard]] std::string resolved_key(const std::string& path)
        {
            std::error_code ec;
            const auto resolved = std::filesystem::weakly_canonical(kaarne::path_from_utf8(path), ec);
            if (ec || path.empty())
            {
                return {};
            }
            std::string text = kaarne::utf8_string(resolved);
            std::replace(text.begin(), text.end(), '\\', '/');
            while (text.size() > 1 && text.back() == '/')
            {
                text.pop_back();
            }
            return Platform::path_key(std::move(text));
        }

        [[nodiscard]] bool same_folder(const std::string& a, const std::string& b)
        {
            const std::string key = resolved_key(a);
            return !key.empty() && key == resolved_key(b);
        }

        // `path` is `folder` or lies under it, every link resolved on both sides.
        [[nodiscard]] bool at_or_under(const std::string& folder, const std::string& path)
        {
            const std::string root = resolved_key(folder);
            const std::string key = resolved_key(path);
            return !root.empty() && (key == root || key.starts_with(root.ends_with('/') ? root : root + "/"));
        }

        [[nodiscard]] nlohmann::json report_object(const std::string& report_json)
        {
            auto report = nlohmann::json::parse(report_json, nullptr, false);
            return report.is_object() ? report : nlohmann::json::object();
        }

        // Adds `copies` to report["foreignCopies"], an entry of the same job and path kept once.
        void merge_foreign_copies(nlohmann::json& report, const std::vector<JobForeignCopy>& copies)
        {
            if (copies.empty())
            {
                return;
            }
            auto& list = report[kForeignCopiesKey];
            if (!list.is_array())
            {
                list = nlohmann::json::array();
            }
            for (const auto& copy : copies)
            {
                const bool there = std::any_of(list.begin(), list.end(), [&copy](const nlohmann::json& entry) {
                    return entry.is_object() && entry.value("job", std::string{}) == copy.job_id && entry.value("path", std::string{}) == copy.path;
                });
                if (!there)
                {
                    list.push_back(nlohmann::json{{"job", copy.job_id}, {"path", copy.path}, {"note", copy.note}});
                }
            }
        }

        // The folder params a job of this row renames by (MoveRoot's rename phase, also run by rename_workspace);
        // nullopt = none, or unreadable (its phases refuse those themselves).
        [[nodiscard]] std::optional<MoveRootParams> folder_params_of(const JobRow& row)
        {
            if (row.kind == kMoveRootKind)
            {
                auto params = parse_move_root_params(row.params_json);
                return params ? std::optional<MoveRootParams>(std::move(*params)) : std::nullopt;
            }
            if (row.kind == kRenameWorkspaceKind)
            {
                auto params = parse_rename_workspace_params(row.params_json);
                return params ? std::move(params->folders) : std::nullopt;
            }
            return std::nullopt;
        }

        // What the runner adds to a dry-run report: for a job that renames folders the data root that prepared it, and the
        // copies it found that are not this root's. Nothing of either (or a report that is not a JSON object) = as it is.
        [[nodiscard]] std::string report_of_root(const JobRow& row, std::string report_json, const JobOwnRoot& own,
                                                 const std::vector<JobForeignCopy>& foreign)
        {
            auto report = nlohmann::json::parse(report_json, nullptr, false);
            const bool stamp = !own.data_root.empty() && folder_params_of(row).has_value();
            if (!report.is_object() || (!stamp && foreign.empty()))
            {
                return report_json;
            }
            if (stamp)
            {
                report[kDataRootKey] = own.data_root;
            }
            merge_foreign_copies(report, foreign);
            return report.dump();
        }
    } // namespace

    bool is_job_status(std::string_view status)
    {
        constexpr std::array<std::string_view, 9> kStatuses{
            "dry_run", "awaiting_confirmation", "prepared", "running", "interrupted", "failed", "done", "undone", "cancelled"};
        return std::find(kStatuses.begin(), kStatuses.end(), status) != kStatuses.end();
    }

    bool job_status_is_final(std::string_view source, std::string_view status)
    {
        if (status == "done" || status == "undone" || status == "cancelled")
        {
            return true;
        }
        return status == "failed" && source != "runner";
    }

    bool job_status_holds(std::string_view status)
    {
        return status == "prepared" || status == "running" || status == "interrupted" || status == "failed";
    }

    // ---- task rows ----------------------------------------------------------------

    std::expected<void, Error> record_task_job_start(Database& db, const JobTaskStart& start)
    {
        if (start.job_id.empty() || start.kind.empty())
        {
            return std::unexpected(store_error("record_task_job_start: job_id and kind are required"));
        }
        const nlohmann::json params{{"repo", start.repo}, {"filesTotal", start.files_total}};
        auto stmt = prepare(db,
                            "INSERT INTO job (job_id, kind, source, status, description, repos_json, params_json, created_by, created_at, "
                            "started_at, updated_at, owner_pid, owner_start_token) VALUES (?1, ?2, 'task', 'running', ?3, ?4, ?5, ?6, "
                            "COALESCE(?7, {NOW}), COALESCE(?7, {NOW}), {NOW}, ?8, ?9) ON CONFLICT(job_id) DO NOTHING",
                            {start.job_id, start.kind, text_or_null(start.description),
                             repos_to_json(start.repo.empty() ? std::vector<std::string>{} : std::vector<std::string>{start.repo}),
                             params.dump(), text_or_null(start.created_by), text_or_null(start.started_at), start.owner.pid,
                             start.owner.start_token});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto done = step_count(*stmt); !done)
        {
            return std::unexpected(done.error());
        }
        return {};
    }

    std::expected<void, Error> record_task_job_summary(Database& db, const JobTaskSummary& summary)
    {
        const auto& start = summary.start;
        if (start.job_id.empty() || start.kind.empty())
        {
            return std::unexpected(store_error("record_task_job_summary: job_id and kind are required"));
        }
        if (summary.status != "done" && summary.status != "failed" && summary.status != "cancelled")
        {
            return std::unexpected(store_error("record_task_job_summary: status must be done, failed or cancelled"));
        }
        const auto warnings = cut(summary.warnings);
        const auto errors = cut(summary.errors);
        const nlohmann::json params{{"repo", start.repo}, {"filesTotal", start.files_total}};
        const nlohmann::json report{
            {"outcome", summary.outcome},
            {"filesTotal", start.files_total},
            {"filesProcessed", summary.files_processed},
            {"filesSkipped", summary.files_skipped},
            {"filesWarned", summary.files_warned},
            {"filesErrored", summary.files_errored},
            {"warnings", warnings},
            {"errors", errors},
        };
        auto stmt = prepare(
            db,
            "INSERT INTO job (job_id, kind, source, status, description, repos_json, params_json, report_json, created_by, "
            "created_at, started_at, finished_at, updated_at, warning_count, error_count, error) VALUES (?1, ?2, 'task', ?3, ?4, "
            "?5, ?6, ?7, ?8, COALESCE(?9, {NOW}), COALESCE(?9, {NOW}), COALESCE(?10, {NOW}), {NOW}, ?11, ?12, ?13) "
            "ON CONFLICT(job_id) DO UPDATE SET status = excluded.status, report_json = excluded.report_json, "
            "finished_at = excluded.finished_at, updated_at = excluded.updated_at, warning_count = excluded.warning_count, "
            "error_count = excluded.error_count, error = excluded.error, owner_pid = NULL, owner_start_token = NULL",
            {start.job_id, start.kind, summary.status, text_or_null(start.description),
             repos_to_json(start.repo.empty() ? std::vector<std::string>{} : std::vector<std::string>{start.repo}), params.dump(),
             report.dump(), text_or_null(start.created_by), text_or_null(start.started_at), text_or_null(summary.finished_at),
             std::max<std::int64_t>(0, summary.files_warned), std::max<std::int64_t>(0, summary.files_errored),
             errors.empty() ? BindValue{nullptr} : BindValue{errors.front()}});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto done = step_count(*stmt); !done)
        {
            return std::unexpected(done.error());
        }
        if (auto pruned = prune_task_jobs(db, kJobTaskRetention); !pruned)
        {
            return std::unexpected(pruned.error());
        }
        return {};
    }

    std::expected<int, Error> prune_task_jobs(Database& db, int keep)
    {
        auto stmt = prepare(db,
                            "DELETE FROM job WHERE source = 'task' AND finished_at IS NOT NULL AND job_id NOT IN (SELECT job_id FROM job "
                            "WHERE source = 'task' AND finished_at IS NOT NULL ORDER BY finished_at DESC, job_id DESC LIMIT ?1) RETURNING job_id",
                            {static_cast<std::int64_t>(std::max(1, keep))});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        return step_count(*stmt);
    }

    // ---- every row ----------------------------------------------------------------------

    std::expected<std::optional<JobRow>, Error> get_job(Database& db, std::string_view job_id)
    {
        auto stmt = prepare(db, std::string(kJobSelect) + "WHERE job_id = ?1", {std::string(job_id)});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<JobRow>{};
        }
        return std::optional<JobRow>{row_from_statement(*stmt)};
    }

    std::expected<std::vector<JobRow>, Error> list_jobs(Database& db, const JobListFilter& filter)
    {
        std::string sql(kJobSelect);
        std::vector<BindValue> values;
        std::vector<std::string> where;
        if (!filter.statuses.empty())
        {
            where.push_back("status IN " + in_list(static_cast<int>(values.size()) + 1, filter.statuses.size()));
            for (const auto& status : filter.statuses)
            {
                values.emplace_back(status);
            }
        }
        if (!filter.kind.empty())
        {
            values.emplace_back(filter.kind);
            where.push_back("kind = ?" + std::to_string(values.size()));
        }
        if (!filter.source.empty())
        {
            values.emplace_back(filter.source);
            where.push_back("source = ?" + std::to_string(values.size()));
        }
        for (std::size_t i = 0; i < where.size(); ++i)
        {
            sql += (i == 0 ? "WHERE " : " AND ") + where[i];
        }
        values.emplace_back(static_cast<std::int64_t>(std::clamp(filter.limit, 1, 500)));
        sql += " ORDER BY created_at DESC, job_id DESC LIMIT ?" + std::to_string(values.size());
        values.emplace_back(static_cast<std::int64_t>(std::max(0, filter.offset)));
        sql += " OFFSET ?" + std::to_string(values.size());
        auto stmt = prepare(db, sql, values);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<JobRow> rows;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return rows;
            }
            rows.push_back(row_from_statement(*stmt));
        }
    }

    std::expected<std::vector<std::string>, Error> close_interrupted_jobs(
        Database& db, const std::function<bool(std::int64_t pid, std::int64_t start_token)>& owner_alive)
    {
        // Read first, write after: no statement is stepped while another writes (the Postgres driver's rule too).
        std::vector<std::string> gone;
        {
            auto stmt = prepare(db, "SELECT job_id, owner_pid, owner_start_token FROM job WHERE status = 'running' ORDER BY job_id", {});
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            while (true)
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
                const bool owned = !stmt->column_is_null(1) && !stmt->column_is_null(2);
                if (!owned || !owner_alive || !owner_alive(stmt->column_int64(1), stmt->column_int64(2)))
                {
                    gone.push_back(stmt->column_text(0));
                }
            }
        }
        std::vector<std::string> closed;
        for (const auto& job_id : gone)
        {
            auto moved = transition_job(db, job_id, {"running"}, "interrupted", "the process running it stopped");
            if (!moved)
            {
                return std::unexpected(moved.error());
            }
            if (*moved)
            {
                closed.push_back(job_id);
            }
        }
        return closed;
    }

    std::expected<bool, Error> interrupt_job_of_stopped_owner(Database& db, std::string_view job_id, std::string_view kind, const JobOwner& owner,
                                                              std::string_view error)
    {
        // The same row change transition_job(running -> interrupted) makes, plus the kind and the owner in the WHERE: a
        // compare-and-set on the identity that was judged gone, so a row resumed by another process meanwhile -- or a row of
        // a kind the caller cannot run -- is never touched.
        auto stmt = prepare(db,
                            "UPDATE job SET status = 'interrupted', error = ?2, updated_at = {NOW}, owner_pid = NULL, owner_start_token = NULL "
                            "WHERE job_id = ?1 AND source = 'runner' AND status = 'running' AND owner_pid = ?3 AND owner_start_token = ?4 AND kind = ?5 "
                            "RETURNING job_id",
                            {std::string(job_id), text_or_null(error), owner.pid, owner.start_token, std::string(kind)});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto count = step_count(*stmt);
        if (!count)
        {
            return std::unexpected(count.error());
        }
        return *count > 0;
    }

    std::expected<void, Error> job_update_rows(
        Database& db, std::int64_t from, std::int64_t horizon, int page_rows, const std::function<void(const JobUpdateRow&)>& on_row)
    {
        constexpr std::string_view kSecond = "CAST({EPOCH(updated_at)} AS INTEGER)";
        auto stmt = prepare(db,
                            "SELECT job_id, " + std::string(kSecond) + ", status || '|' || batches || '|' || warning_count FROM job WHERE " +
                                std::string(kSecond) + " > ?1 AND " + std::string(kSecond) + " <= ?2 ORDER BY 2, job_id LIMIT ?3",
                            {from, horizon, static_cast<std::int64_t>(std::max(1, page_rows))});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return {};
            }
            on_row(JobUpdateRow{.job_id = stmt->column_text(0), .at_second = stmt->column_int64(1), .fingerprint = stmt->column_text(2)});
        }
    }

    // ---- holds ----------------------------------------------------------------------------------

    std::expected<std::optional<std::string>, Error> find_job_holding_repo(Database& db, std::string_view repo)
    {
        auto stmt = prepare(db,
                            "SELECT job_id, repos_json FROM job WHERE source = 'runner' AND status IN ('prepared', 'running', "
                            "'interrupted', 'failed') ORDER BY created_at, job_id",
                            {});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<std::string>{};
            }
            const auto repos = repos_from_json(text_column(*stmt, 1));
            if (std::find(repos.begin(), repos.end(), repo) != repos.end())
            {
                return std::optional<std::string>{stmt->column_text(0)};
            }
        }
    }

    std::expected<std::optional<std::string>, Error> find_live_task_for_repos(
        Database& db, const std::vector<std::string>& repos, const std::function<bool(std::int64_t pid, std::int64_t start_token)>& owner_alive)
    {
        struct Candidate
        {
            std::string label;
            std::int64_t pid = 0;
            std::int64_t token = 0;
        };
        std::vector<Candidate> candidates;
        {
            auto stmt = prepare(db,
                                "SELECT job_id, kind, repos_json, owner_pid, owner_start_token FROM job WHERE source = 'task' AND "
                                "status = 'running' AND kind IN ('index', 'ingest') AND owner_pid IS NOT NULL AND owner_start_token IS "
                                "NOT NULL ORDER BY job_id",
                                {});
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            while (true)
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
                const auto row_repos = repos_from_json(text_column(*stmt, 2));
                const bool overlaps = std::any_of(row_repos.begin(), row_repos.end(), [&repos](const std::string& repo) {
                    return std::find(repos.begin(), repos.end(), repo) != repos.end();
                });
                if (overlaps)
                {
                    candidates.push_back(Candidate{stmt->column_text(1) + " run " + stmt->column_text(0), stmt->column_int64(3), stmt->column_int64(4)});
                }
            }
        }
        for (const auto& candidate : candidates)
        {
            if (owner_alive && owner_alive(candidate.pid, candidate.token))
            {
                return std::optional<std::string>{candidate.label};
            }
        }
        return std::optional<std::string>{};
    }

    // ---- runner rows ------------------------------------------------------------------------

    std::expected<void, Error> insert_runner_job(Database& db, const JobRow& row)
    {
        if (row.job_id.empty() || row.kind.empty())
        {
            return std::unexpected(store_error("insert_runner_job: job_id and kind are required"));
        }
        auto stmt = prepare(db,
                            "INSERT INTO job (job_id, kind, source, status, params_json, created_by, created_at, updated_at) "
                            "VALUES (?1, ?2, 'runner', 'dry_run', ?3, ?4, {NOW}, {NOW})",
                            {row.job_id, row.kind, row.params_json.empty() ? std::string("{}") : row.params_json, text_or_null(row.created_by)});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto done = step_count(*stmt); !done)
        {
            return std::unexpected(done.error());
        }
        return {};
    }

    std::expected<bool, Error> set_job_dry_run_result(
        Database& db, std::string_view job_id, std::string_view report_json, std::int64_t expected_count, const std::vector<std::string>& repos)
    {
        auto stmt = prepare(db,
                            "UPDATE job SET status = 'awaiting_confirmation', report_json = ?2, expected_count = ?3, repos_json = ?4, "
                            "error = NULL, updated_at = {NOW} WHERE job_id = ?1 AND source = 'runner' AND status IN ('dry_run', "
                            "'awaiting_confirmation') RETURNING job_id",
                            {std::string(job_id), std::string(report_json), expected_count, repos_to_json(repos)});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto count = step_count(*stmt);
        if (!count)
        {
            return std::unexpected(count.error());
        }
        return *count > 0;
    }

    std::expected<bool, Error> transition_job(
        Database& db, std::string_view job_id, const std::vector<std::string>& from, std::string_view to, std::string_view error)
    {
        if (!is_job_status(to) || from.empty())
        {
            return std::unexpected(store_error("transition_job: unknown target status or empty source set"));
        }
        std::vector<BindValue> values{std::string(job_id), std::string(to), text_or_null(error),
                                      static_cast<std::int64_t>(runner_status_stamps_finish(to) ? 1 : 0),
                                      static_cast<std::int64_t>(to == "running" ? 1 : 0)};
        const std::string sql = "UPDATE job SET status = ?2, error = ?3, updated_at = {NOW}, finished_at = CASE WHEN ?4 = 1 THEN {NOW} "
                                "ELSE finished_at END, owner_pid = CASE WHEN ?5 = 1 THEN owner_pid ELSE NULL END, owner_start_token = "
                                "CASE WHEN ?5 = 1 THEN owner_start_token ELSE NULL END WHERE job_id = ?1 AND status IN " +
                                in_list(static_cast<int>(values.size()) + 1, from.size()) + " RETURNING job_id";
        for (const auto& status : from)
        {
            values.emplace_back(status);
        }
        auto stmt = prepare(db, sql, values);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto count = step_count(*stmt);
        if (!count)
        {
            return std::unexpected(count.error());
        }
        return *count > 0;
    }

    std::expected<bool, Error> start_runner_job(Database& db, std::string_view job_id, const JobOwner& owner)
    {
        auto stmt = prepare(db,
                            "UPDATE job SET status = 'running', error = NULL, finished_at = NULL, started_at = COALESCE(started_at, {NOW}), "
                            "updated_at = {NOW}, owner_pid = ?2, owner_start_token = ?3 WHERE job_id = ?1 AND source = 'runner' AND "
                            "status IN ('prepared', 'interrupted', 'failed') RETURNING job_id",
                            {std::string(job_id), owner.pid, owner.start_token});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto count = step_count(*stmt);
        if (!count)
        {
            return std::unexpected(count.error());
        }
        return *count > 0;
    }

    std::expected<void, Error> set_job_backup_path(Database& db, std::string_view job_id, std::string_view path)
    {
        auto stmt = prepare(db, "UPDATE job SET backup_path = ?2, updated_at = {NOW} WHERE job_id = ?1",
                            {std::string(job_id), text_or_null(path)});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto done = step_count(*stmt); !done)
        {
            return std::unexpected(done.error());
        }
        return {};
    }

    std::expected<std::vector<JobBackupCopy>, Error> list_prunable_job_backups(Database& db, int keep, std::string_view protect_job_id)
    {
        std::vector<JobBackupCopy> out;
        if (keep < 1)
        {
            return out;
        }
        // The protected (just finished) job is one of the `keep` newest and is left out of the list, so the rest
        // skip keep - 1 rows. A tie in finished_at (one second resolution) cannot cost the protected job its copy.
        const std::int64_t skip = keep - (protect_job_id.empty() ? 0 : 1);
        auto stmt = prepare(db,
                            "SELECT job_id, backup_path FROM job WHERE source = 'runner' AND status = 'done' AND backup_path IS NOT NULL "
                            "AND backup_path <> '' AND job_id <> ?1 ORDER BY finished_at DESC, job_id DESC LIMIT 100000 OFFSET ?2",
                            {std::string(protect_job_id), skip});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return out;
            }
            out.push_back(JobBackupCopy{.job_id = stmt->column_text(0), .path = stmt->column_text(1)});
        }
    }

    std::expected<std::string, Error> job_database_file(Database& db)
    {
        if (db.dialect() != Dialect::Sqlite)
        {
            return std::string{};
        }
        auto stmt = Statement::create(db, "PRAGMA database_list"); // seq, name, file
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::string{};
            }
            if (stmt->column_text(1) == "main")
            {
                return text_column(*stmt, 2);
            }
        }
    }

    JobOwnRoot resolve_job_own_root(const std::string& database_file)
    {
        JobOwnRoot own;
        if (database_file.empty())
        {
            return own;
        }
        std::error_code ec;
        const auto absolute = std::filesystem::absolute(kaarne::path_from_utf8(database_file), ec);
        if (ec)
        {
            return own;
        }
        own.data_root = kaarne::utf8_string(absolute.lexically_normal().parent_path());
        const auto settings = Orchestrator::resolve_backup_settings(database_file);
        own.backup_folders = {settings.dir};
        if (settings.default_dir != settings.dir)
        {
            own.backup_folders.push_back(settings.default_dir);
        }
        return own;
    }

    std::optional<std::string> foreign_job_copy(const JobOwnRoot& own, const std::string& path)
    {
        if (own.backup_folders.empty())
        {
            return "this process has no backups folder of its own (no database file)";
        }
        std::error_code ec;
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(kaarne::path_from_utf8(path), ec)))
        {
            return "it is a link";
        }
        for (const auto& folder : own.backup_folders)
        {
            if (at_or_under(folder, path))
            {
                return std::nullopt;
            }
        }
        return "it lies outside the backups folder of this process's data root (" + own.backup_folders.front() + ")";
    }

    std::optional<std::string> foreign_folder_refusal(const JobRow& row, const JobOwnRoot& own)
    {
        const auto params = own.data_root.empty() ? std::nullopt : folder_params_of(row);
        if (!params)
        {
            return std::nullopt;
        }
        std::vector<MoveRootPair> pairs{{params->from, params->to}};
        pairs.insert(pairs.end(), params->folders.begin(), params->folders.end());
        std::vector<MoveRootPair> renamed; // what the job renames itself: `from` is a stored Kaarne root or lies under one
        for (const auto& pair : pairs)
        {
            if (std::ranges::any_of(params->kaarne_roots, [&pair](const MoveRootRoot& root) {
                    return rebase_path_prefix(pair.from, root.path, root.path).has_value();
                }))
            {
                renamed.push_back(pair);
            }
        }
        if (renamed.empty())
        {
            return std::nullopt;
        }
        const auto report = report_object(row.report_json);
        if (const std::string prepared_on = report.contains(kDataRootKey) && report[kDataRootKey].is_string() ? report[kDataRootKey].get<std::string>()
                                                                                                              : std::string{};
            !prepared_on.empty())
        {
            bool own_job = same_folder(prepared_on, own.data_root);
            for (const auto& pair : pairs) // the job moves the data root itself: prepared before that move, run after it
            {
                const auto moved = rebase_path_prefix(prepared_on, pair.from, pair.to);
                own_job = own_job || (moved && same_folder(*moved, own.data_root));
            }
            if (own_job)
            {
                return std::nullopt;
            }
            return "job " + row.job_id + " was prepared on the data root \"" + prepared_on + "\", this process runs on \"" + own.data_root +
                   "\": it would rename \"" + renamed.front().from +
                   "\", a folder of that data root; nothing was renamed -- run it there, or create the job again here";
        }
        const std::array<std::string, 4> roots{
            kaarne::utf8_string(Orchestrator::central_worktrees_root()), kaarne::utf8_string(Orchestrator::build_root()),
            kaarne::utf8_string(Orchestrator::cache_root()), kaarne::utf8_string(Orchestrator::wait_attachments_root())};
        for (const auto& pair : renamed)
        {
            // `to` too: the job renames a root, and this process is configured with the root's new place already.
            if (std::ranges::none_of(roots, [&pair](const std::string& root) { return at_or_under(root, pair.from) || at_or_under(root, pair.to); }))
            {
                return "job " + row.job_id + " does not say which data root prepared it and would rename \"" + pair.from +
                       "\", which lies under no worktrees, build, cache or attachments root of this process; nothing was renamed -- create the "
                       "job again here";
            }
        }
        return std::nullopt;
    }

    std::expected<void, Error> add_job_foreign_copies(Database& db, std::string_view job_id, const std::vector<JobForeignCopy>& copies)
    {
        auto row = get_job(db, job_id);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (copies.empty() || !*row)
        {
            return {};
        }
        auto report = report_object((*row)->report_json);
        merge_foreign_copies(report, copies);
        auto stmt = prepare(db, "UPDATE job SET report_json = ?2, updated_at = {NOW} WHERE job_id = ?1", {std::string(job_id), report.dump()});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto done = step_count(*stmt); !done)
        {
            return std::unexpected(done.error());
        }
        return {};
    }

    std::vector<JobBackupPruned> remove_job_backup_copies(const std::vector<JobBackupCopy>& copies, const JobOwnRoot& own)
    {
        std::vector<JobBackupPruned> out;
        for (const auto& copy : copies)
        {
            JobBackupPruned result{.job_id = copy.job_id, .path = copy.path};
            const std::filesystem::path path = kaarne::path_from_utf8(copy.path);
            const std::string name = kaarne::utf8_string(path.filename());
            // Only what a job copy is called: a row that names some other file is never trusted with a delete.
            if (!name.starts_with("kaarne.db.pre-job-") && !name.starts_with("kaarne-pre-"))
            {
                result.note = "not named like a job copy; left alone";
                out.push_back(std::move(result));
                continue;
            }
            std::error_code ec;
            if (!std::filesystem::is_regular_file(path, ec))
            {
                result.note = "already gone";
                out.push_back(std::move(result));
                continue;
            }
            // The row may have come with a copy of another data root's database: its path is that root's file, not ours.
            if (auto why = foreign_job_copy(own, copy.path))
            {
                result.foreign = true;
                result.note = *why + "; left alone";
                out.push_back(std::move(result));
                continue;
            }
            result.bytes = std::filesystem::file_size(path, ec);
            ec.clear();
            result.removed = std::filesystem::remove(path, ec);
            if (ec)
            {
                result.note = "could not delete: " + ec.message();
            }
            out.push_back(std::move(result));
        }
        return out;
    }

    std::expected<bool, Error> advance_job_cursor(
        Database& db, std::string_view job_id, std::string_view phase, std::string_view phase_cursor, bool finished)
    {
        auto stmt = prepare(db,
                            "UPDATE job SET phase = ?2, phase_cursor = ?3, batches = batches + 1, updated_at = {NOW}, "
                            "status = CASE WHEN ?4 = 1 THEN 'done' ELSE status END, finished_at = CASE WHEN ?4 = 1 THEN {NOW} ELSE "
                            "finished_at END, owner_pid = CASE WHEN ?4 = 1 THEN NULL ELSE owner_pid END, owner_start_token = CASE WHEN "
                            "?4 = 1 THEN NULL ELSE owner_start_token END WHERE job_id = ?1 AND status = 'running' RETURNING job_id",
                            {std::string(job_id), std::string(phase), std::string(phase_cursor), static_cast<std::int64_t>(finished ? 1 : 0)});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto count = step_count(*stmt);
        if (!count)
        {
            return std::unexpected(count.error());
        }
        return *count > 0;
    }

    std::expected<bool, Error> set_job_report_section(Database& db, std::string_view job_id, std::string_view key, std::string_view value_json)
    {
        auto value = nlohmann::json::parse(value_json, nullptr, false);
        if (value.is_discarded())
        {
            return std::unexpected(store_error("set_job_report_section: the value for \"" + std::string(key) + "\" is not JSON"));
        }
        auto row = get_job(db, job_id);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row || (*row)->status != "running")
        {
            return false;
        }
        auto report = nlohmann::json::parse((*row)->report_json, nullptr, false);
        if (report.is_discarded() || !report.is_object())
        {
            report = nlohmann::json::object();
        }
        report[std::string(key)] = std::move(value);
        auto stmt = prepare(db, "UPDATE job SET report_json = ?2, updated_at = {NOW} WHERE job_id = ?1 AND status = 'running' RETURNING job_id",
                            {std::string(job_id), report.dump()});
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto count = step_count(*stmt);
        if (!count)
        {
            return std::unexpected(count.error());
        }
        return *count > 0;
    }

    // ---- the runner -----------------------------------------------------------------------------

    JobRunner::JobRunner(WriteQueue& queue, JobRunnerHooks hooks)
        : queue_(queue), hooks_(std::move(hooks)), thread_([this](std::stop_token stop) { worker(std::move(stop)); })
    {
    }

    JobRunner::~JobRunner()
    {
        thread_.request_stop();
        cv_.notify_all();
        if (thread_.joinable())
        {
            thread_.join();
        }
    }

    void JobRunner::log(std::string_view line) const
    {
        if (hooks_.log)
        {
            hooks_.log(line);
        }
    }

    std::expected<void, Error> JobRunner::register_kind(JobKind kind)
    {
        if (kind.kind.empty() || !kind.dry_run || kind.phases.empty())
        {
            return std::unexpected(store_error("register_kind: a kind needs a name, a dry run and at least one phase"));
        }
        for (const auto& phase : kind.phases)
        {
            if (phase.name.empty() || !phase.run_batch)
            {
                return std::unexpected(store_error("register_kind: kind \"" + kind.kind + "\" has a phase without a name or a batch function"));
            }
        }
        const std::lock_guard lock(mutex_);
        if (kinds_.contains(kind.kind))
        {
            return std::unexpected(store_error("register_kind: kind \"" + kind.kind + "\" is already registered"));
        }
        std::string name = kind.kind;
        kinds_.emplace(std::move(name), std::move(kind));
        return {};
    }

    bool JobRunner::has_kind(std::string_view kind) const
    {
        const std::lock_guard lock(mutex_);
        return kinds_.find(kind) != kinds_.end();
    }

    bool JobRunner::is_active(std::string_view job_id) const
    {
        const std::lock_guard lock(mutex_);
        return active_ == job_id || std::find(pending_.begin(), pending_.end(), job_id) != pending_.end();
    }

    bool JobRunner::wait_idle(std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(mutex_);
        return idle_cv_.wait_for(lock, timeout, [this] { return pending_.empty() && active_.empty(); });
    }

    void JobRunner::enqueue(const std::string& job_id)
    {
        {
            const std::lock_guard lock(mutex_);
            pending_.push_back(job_id);
        }
        cv_.notify_all();
    }

    std::expected<JobRow, Error> JobRunner::create(std::string_view kind_name, std::string_view params_json, std::string_view created_by, std::string job_id)
    {
        std::optional<JobKind> kind;
        {
            const std::lock_guard lock(mutex_);
            if (const auto found = kinds_.find(kind_name); found != kinds_.end())
            {
                kind = found->second;
            }
        }
        if (!kind)
        {
            return std::unexpected(store_error("no job kind \"" + std::string(kind_name) + "\" is registered"));
        }
        if (job_id.empty())
        {
            job_id = new_job_id();
        }
        const auto own = own_root();
        if (!own)
        {
            return std::unexpected(own.error());
        }
        JobRow row;
        row.job_id = job_id;
        row.kind = kind->kind;
        row.params_json = params_json.empty() ? std::string("{}") : std::string(params_json);
        row.created_by = std::string(created_by);
        if (auto inserted = queue_.submit([row](Database& db) { return insert_runner_job(db, row); }).get(); !inserted)
        {
            return std::unexpected(inserted.error());
        }
        const JobContext context{.job_id = job_id, .params_json = row.params_json};
        const auto foreign = foreign_copies_of(row, *own);
        auto ran = queue_
                       .submit([&kind, &row, &context, &own, &foreign](Database& db) -> std::expected<JobRow, Error> {
                           auto dry = kind->dry_run(db, context);
                           if (!dry)
                           {
                               if (auto failed = transition_job(db, context.job_id, {"dry_run"}, "failed", "dry run failed: " + dry.error().message);
                                   !failed)
                               {
                                   return std::unexpected(failed.error());
                               }
                           }
                           else if (auto set = set_job_dry_run_result(db, context.job_id, report_of_root(row, dry->report_json, *own, foreign),
                                                                      dry->expected_count, dry->repos);
                                    !set)
                           {
                               return std::unexpected(set.error());
                           }
                           auto read = get_job(db, context.job_id);
                           if (!read)
                           {
                               return std::unexpected(read.error());
                           }
                           if (!*read)
                           {
                               return std::unexpected(store_error("job " + context.job_id + " vanished after its dry run"));
                           }
                           return **read;
                       })
                       .get();
        if (ran)
        {
            log("job " + job_id + " (" + kind->kind + "): dry run -> " + ran->status +
                (ran->expected_count ? ", expected count " + std::to_string(*ran->expected_count) : std::string{}));
        }
        return ran;
    }

    std::expected<JobAction, Error> JobRunner::confirm(std::string_view job_id_view, std::int64_t expected_count)
    {
        const std::string job_id(job_id_view);
        auto read = queue_.submit([job_id](Database& db) { return get_job(db, job_id); }).get();
        if (!read)
        {
            return std::unexpected(read.error());
        }
        JobAction action;
        if (!*read)
        {
            action.refusal = "no job " + job_id;
            return action;
        }
        action.row = **read;
        if (action.row.source != "runner")
        {
            action.refusal = "job " + job_id + " is a " + action.row.kind + " run; only a phased job is confirmed";
            return action;
        }
        if (action.row.status != "awaiting_confirmation")
        {
            action.refusal = "job " + job_id + " is " + action.row.status + ", not awaiting confirmation";
            return action;
        }
        std::optional<JobKind> kind;
        {
            const std::lock_guard lock(mutex_);
            if (const auto found = kinds_.find(action.row.kind); found != kinds_.end())
            {
                kind = found->second;
            }
        }
        if (!kind)
        {
            action.refusal = "job kind \"" + action.row.kind + "\" is not registered in this process";
            return action;
        }
        const auto own = own_root();
        if (!own)
        {
            return std::unexpected(own.error());
        }
        if (auto refusal = foreign_folder_refusal(action.row, *own))
        {
            action.refusal = *refusal;
            return action;
        }
        const auto foreign = foreign_copies_of(action.row, *own);
        const JobContext context{.job_id = job_id, .params_json = action.row.params_json};
        auto dry = queue_.submit([&kind, &context](Database& db) { return kind->dry_run(db, context); }).get();
        if (!dry)
        {
            action.refusal = "the dry run failed again: " + dry.error().message;
            return action;
        }
        dry->report_json = report_of_root(action.row, std::move(dry->report_json), *own, foreign);
        if (dry->expected_count != expected_count)
        {
            auto stored = queue_
                              .submit([job_id, report = dry->report_json, count = dry->expected_count, repos = dry->repos](Database& db) {
                                  return set_job_dry_run_result(db, job_id, report, count, repos);
                              })
                              .get();
            if (!stored)
            {
                return std::unexpected(stored.error());
            }
            action.refusal = "the count changed: the dry run now finds " + std::to_string(dry->expected_count) + ", not " +
                             std::to_string(expected_count) + "; read the new report and confirm again with expectedCount=" +
                             std::to_string(dry->expected_count);
        }
        else
        {
            // The row reads 'prepared' (a hold every Kaarne process sees) BEFORE the hold hook looks for a live
            // index run of these repos: a run that starts after this commit sees the hold and refuses; one that
            // started before it has its start row committed by now, and the hook finds it.
            auto moved = queue_
                             .submit([job_id, report = dry->report_json, count = dry->expected_count,
                                      repos = dry->repos](Database& db) -> std::expected<bool, Error> {
                                 auto transaction = Transaction::begin(db);
                                 if (!transaction)
                                 {
                                     return std::unexpected(transaction.error());
                                 }
                                 auto set = set_job_dry_run_result(db, job_id, report, count, repos);
                                 if (!set || !*set)
                                 {
                                     return set;
                                 }
                                 auto prepared = transition_job(db, job_id, {"awaiting_confirmation"}, "prepared");
                                 if (!prepared || !*prepared)
                                 {
                                     return prepared;
                                 }
                                 if (auto committed = transaction->commit(); !committed)
                                 {
                                     return std::unexpected(committed.error());
                                 }
                                 return true;
                             })
                             .get();
            if (!moved)
            {
                return std::unexpected(moved.error());
            }
            if (!*moved)
            {
                action.refusal = "job " + job_id + " changed state while it was being confirmed";
            }
            else if (const auto holder = hooks_.hold ? hooks_.hold(job_id, dry->repos) : std::nullopt)
            {
                action.refusal = "a repo of this job is held: " + *holder + " in progress; confirm again when it ends";
                auto reverted =
                    queue_.submit([job_id](Database& db) { return transition_job(db, job_id, {"prepared"}, "awaiting_confirmation"); }).get();
                if (!reverted)
                {
                    log("job " + job_id + ": could not move back to awaiting_confirmation: " + reverted.error().message);
                }
            }
            else
            {
                action.accepted = true;
                log("job " + job_id + " (" + kind->kind + "): confirmed with count " + std::to_string(expected_count));
                if (!kind->pause_after_prepare)
                {
                    enqueue(job_id);
                }
            }
        }
        auto after = queue_.submit([job_id](Database& db) { return get_job(db, job_id); }).get();
        if (after && *after)
        {
            action.row = **after;
        }
        return action;
    }

    std::expected<JobAction, Error> JobRunner::resume(std::string_view job_id_view)
    {
        const std::string job_id(job_id_view);
        auto read = queue_.submit([job_id](Database& db) { return get_job(db, job_id); }).get();
        if (!read)
        {
            return std::unexpected(read.error());
        }
        JobAction action;
        if (!*read)
        {
            action.refusal = "no job " + job_id;
            return action;
        }
        action.row = **read;
        if (action.row.source != "runner")
        {
            action.refusal = "job " + job_id + " is a " + action.row.kind + " run, which is not resumable: start the run again";
            return action;
        }
        if (action.row.status != "prepared" && action.row.status != "interrupted" && action.row.status != "failed")
        {
            action.refusal = "job " + job_id + " is " + action.row.status + "; only a prepared, interrupted or failed job resumes";
            return action;
        }
        if (!has_kind(action.row.kind))
        {
            action.refusal = "job kind \"" + action.row.kind + "\" is not registered in this process";
            return action;
        }
        if (is_active(job_id))
        {
            action.refusal = "job " + job_id + " is already queued or running";
            return action;
        }
        const auto own = own_root();
        if (!own)
        {
            return std::unexpected(own.error());
        }
        if (auto refusal = foreign_folder_refusal(action.row, *own))
        {
            action.refusal = *refusal;
            return action;
        }
        if (hooks_.hold)
        {
            if (const auto holder = hooks_.hold(job_id, action.row.repos))
            {
                action.refusal = "a repo of this job is held: " + *holder + " in progress";
                return action;
            }
        }
        action.accepted = true;
        log("job " + job_id + ": resume from " + action.row.status + " at phase \"" + action.row.phase + "\" cursor \"" +
            action.row.phase_cursor + "\"");
        enqueue(job_id);
        return action;
    }

    std::expected<JobAction, Error> JobRunner::cancel(std::string_view job_id_view)
    {
        const std::string job_id(job_id_view);
        bool running_now = false;
        {
            const std::lock_guard lock(mutex_);
            if (active_ == job_id)
            {
                active_stop_.request_stop();
                running_now = true;
            }
        }
        auto read = queue_.submit([job_id](Database& db) { return get_job(db, job_id); }).get();
        if (!read)
        {
            return std::unexpected(read.error());
        }
        JobAction action;
        if (!*read)
        {
            action.refusal = "no job " + job_id;
            return action;
        }
        action.row = **read;
        if (action.row.source != "runner")
        {
            action.refusal = "job " + job_id + " is a " + action.row.kind + " run; cancel it through its task";
            return action;
        }
        if (running_now)
        {
            action.accepted = true;
            log("job " + job_id + ": cancel requested while running; it stops before its next batch and reads interrupted");
            idle_cv_.notify_all();
            return action;
        }
        const auto& status = action.row.status;
        const bool before_apply = status == "dry_run" || status == "awaiting_confirmation" || status == "prepared";
        const bool nothing_committed = (status == "interrupted" || status == "failed") && action.row.batches == 0;
        if (!before_apply && !nothing_committed)
        {
            action.refusal = status == "interrupted" || status == "failed"
                ? "job " + job_id + " has " + std::to_string(action.row.batches) + " committed batch(es) up to phase \"" + action.row.phase +
                      "\"; resume it, or reverse it with its inverse job"
                : "job " + job_id + " is " + status + " and cannot be cancelled";
            return action;
        }
        auto moved = queue_
                         .submit([job_id](Database& db) {
                             return transition_job(db, job_id, {"dry_run", "awaiting_confirmation", "prepared", "interrupted", "failed"}, "cancelled");
                         })
                         .get();
        if (!moved)
        {
            return std::unexpected(moved.error());
        }
        if (!*moved)
        {
            action.refusal = "job " + job_id + " changed state while it was being cancelled";
            return action;
        }
        // A run queued by an earlier resume never starts now (its start_runner_job would refuse a cancelled row anyway).
        {
            const std::lock_guard lock(mutex_);
            std::erase(pending_, job_id);
        }
        idle_cv_.notify_all();
        if (hooks_.release)
        {
            hooks_.release(job_id);
        }
        action.accepted = true;
        auto after = queue_.submit([job_id](Database& db) { return get_job(db, job_id); }).get();
        if (after && *after)
        {
            action.row = **after;
        }
        log("job " + job_id + ": cancelled");
        return action;
    }

    std::expected<int, Error> JobRunner::restore_holds()
    {
        auto rows = queue_
                        .submit([](Database& db) {
                            JobListFilter filter;
                            filter.statuses = {"prepared", "running", "interrupted", "failed"};
                            filter.source = "runner";
                            filter.limit = 500;
                            return list_jobs(db, filter);
                        })
                        .get();
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        int taken = 0;
        for (const auto& row : *rows)
        {
            if (!hooks_.hold)
            {
                break;
            }
            if (const auto holder = hooks_.hold(row.job_id, row.repos))
            {
                log("job " + row.job_id + ": could not re-take its hold at start-up, " + *holder + " holds a repo of it");
                continue;
            }
            ++taken;
        }
        return taken;
    }

    void JobRunner::worker(std::stop_token stop)
    {
        while (true)
        {
            std::string job_id;
            {
                std::unique_lock lock(mutex_);
                if (!cv_.wait(lock, stop, [this] { return !pending_.empty(); }))
                {
                    return; // stop requested with nothing queued
                }
                job_id = pending_.front();
                pending_.pop_front();
                active_ = job_id;
                active_stop_ = std::stop_source{};
            }
            run_job(job_id, stop);
            {
                const std::lock_guard lock(mutex_);
                active_.clear();
            }
            idle_cv_.notify_all();
            if (stop.stop_requested())
            {
                return;
            }
        }
    }

    int JobRunner::backup_keep() const
    {
        return hooks_.backup_keep ? hooks_.backup_keep() : Orchestrator::resolve_job_backup_keep().value;
    }

    std::expected<JobOwnRoot, Error> JobRunner::own_root()
    {
        std::string file = hooks_.database_file;
        if (file.empty())
        {
            auto asked = queue_.submit([](Database& db) { return job_database_file(db); }).get();
            if (!asked)
            {
                return std::unexpected(store_error("could not read which database file this process runs on: " + asked.error().message));
            }
            file = std::move(*asked);
        }
        return resolve_job_own_root(file);
    }

    std::vector<JobForeignCopy> JobRunner::foreign_copies_of(const JobRow& row, const JobOwnRoot& own)
    {
        std::vector<JobForeignCopy> out;
        if (!row.backup_path.empty())
        {
            if (auto why = foreign_job_copy(own, row.backup_path))
            {
                out.push_back(JobForeignCopy{.job_id = row.job_id, .path = row.backup_path, .note = *why + "; it does not count as this job's copy"});
            }
        }
        auto listed = queue_.submit([keep = backup_keep(), id = row.job_id](Database& db) { return list_prunable_job_backups(db, keep, id); }).get();
        if (!listed)
        {
            log("job " + row.job_id + ": could not list the old database copies: " + listed.error().message);
            return out;
        }
        for (const auto& copy : *listed)
        {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(kaarne::path_from_utf8(copy.path), ec))
            {
                continue; // already gone: the prune is quiet about it too
            }
            if (auto why = foreign_job_copy(own, copy.path))
            {
                out.push_back(JobForeignCopy{.job_id = copy.job_id, .path = copy.path, .note = *why + "; left alone"});
            }
        }
        return out;
    }

    // The prune rule (JobStore.hpp): the job `finished_job_id` just ended done; the copies of older done jobs beyond the
    // newest `keep` go. Never fails the job -- a copy that stays is only disk -- and says what it did in the log.
    void JobRunner::prune_finished_job_copies(const std::string& finished_job_id)
    {
        const int keep = backup_keep();
        auto listed = queue_.submit([keep, &finished_job_id](Database& db) { return list_prunable_job_backups(db, keep, finished_job_id); }).get();
        if (!listed)
        {
            log("job " + finished_job_id + ": could not list the old database copies to prune: " + listed.error().message);
            return;
        }
        const auto own = own_root();
        if (!own)
        {
            log("job " + finished_job_id + ": no old database copy was pruned: " + own.error().message);
            return;
        }
        std::vector<JobForeignCopy> foreign;
        for (const auto& pruned : remove_job_backup_copies(*listed, *own))
        {
            if (pruned.foreign)
            {
                foreign.push_back(JobForeignCopy{.job_id = pruned.job_id, .path = pruned.path, .note = pruned.note});
            }
            if (pruned.removed)
            {
                log("job " + finished_job_id + ": deleted the database copy of job " + pruned.job_id + " (" + std::to_string(pruned.bytes) +
                    " bytes) " + pruned.path + "; the newest " + std::to_string(keep) + " finished jobs keep theirs");
            }
            else if (pruned.note != "already gone")
            {
                log("job " + finished_job_id + ": the database copy of job " + pruned.job_id + " (" + pruned.path + ") stays: " + pruned.note);
            }
        }
        if (foreign.empty())
        {
            return;
        }
        auto noted = queue_.submit([&finished_job_id, &foreign](Database& db) { return add_job_foreign_copies(db, finished_job_id, foreign); }).get();
        if (!noted)
        {
            log("job " + finished_job_id + ": could not note the copies left alone in its report: " + noted.error().message);
        }
    }

    void JobRunner::run_job(const std::string& job_id, std::stop_token shutdown)
    {
        std::stop_token cancel;
        std::optional<JobKind> kind;
        {
            const std::lock_guard lock(mutex_);
            cancel = active_stop_.get_token();
        }
        const auto fail = [this, &job_id](std::string message) {
            log("job " + job_id + ": failed: " + message);
            auto moved = queue_.submit([job_id, message](Database& db) { return transition_job(db, job_id, {"running"}, "failed", message); }).get();
            if (!moved)
            {
                log("job " + job_id + ": could not record the failure: " + moved.error().message);
            }
        };
        auto read = queue_.submit([job_id](Database& db) { return get_job(db, job_id); }).get();
        if (!read || !*read)
        {
            log("job " + job_id + ": cannot run, " + (read ? std::string("no such row") : read.error().message));
            return;
        }
        JobRow row = **read;
        {
            const std::lock_guard lock(mutex_);
            if (const auto found = kinds_.find(row.kind); found != kinds_.end())
            {
                kind = found->second;
            }
        }
        if (!kind)
        {
            log("job " + job_id + ": kind \"" + row.kind + "\" is not registered in this process");
            return;
        }
        auto started = queue_.submit([job_id, owner = hooks_.owner](Database& db) { return start_runner_job(db, job_id, owner); }).get();
        if (!started || !*started)
        {
            log("job " + job_id + ": not started, it is no longer prepared, interrupted or failed" +
                (started ? std::string{} : ": " + started.error().message));
            return;
        }
        const auto& phases = kind->phases;
        std::size_t index = 0;
        if (!row.phase.empty())
        {
            const auto found = std::find_if(phases.begin(), phases.end(), [&row](const JobPhase& phase) { return phase.name == row.phase; });
            if (found == phases.end())
            {
                fail("the recorded phase \"" + row.phase + "\" is not a phase of kind \"" + kind->kind + "\"");
                return;
            }
            index = static_cast<std::size_t>(found - phases.begin());
        }
        std::string cursor = row.phase_cursor;
        bool backup_taken = !row.backup_path.empty();
        // A path of another data root (the row came with a copy of its database) is no copy of THIS database. A relative
        // path names no folder, so nothing says it is another root's.
        if (backup_taken && kaarne::path_from_utf8(row.backup_path).is_absolute())
        {
            const auto own = own_root();
            if (!own)
            {
                fail(own.error().message);
                return;
            }
            if (auto why = foreign_job_copy(*own, row.backup_path))
            {
                backup_taken = false;
                const JobForeignCopy copy{.job_id = job_id, .path = row.backup_path, .note = *why + "; it does not count as this job's copy"};
                log("job " + job_id + ": the recorded database copy " + copy.path + " is not this data root's: " + copy.note);
                auto noted = queue_.submit([&copy](Database& db) { return add_job_foreign_copies(db, copy.job_id, {copy}); }).get();
                if (!noted)
                {
                    log("job " + job_id + ": could not note the foreign copy in its report: " + noted.error().message);
                }
            }
        }
        const JobContext context{.job_id = job_id, .params_json = row.params_json};
        for (; index < phases.size(); ++index)
        {
            const JobPhase& phase = phases[index];
            if (phase.writes && !backup_taken)
            {
                if (hooks_.backup)
                {
                    auto copy = hooks_.backup(job_id);
                    if (!copy)
                    {
                        fail("the database copy before phase \"" + phase.name + "\" failed, nothing was written: " + copy.error().message);
                        return;
                    }
                    if (!copy->empty())
                    {
                        auto recorded = queue_.submit([job_id, path = *copy](Database& db) { return set_job_backup_path(db, job_id, path); }).get();
                        if (!recorded)
                        {
                            fail("could not record the database copy " + *copy + ": " + recorded.error().message);
                            return;
                        }
                    }
                }
                backup_taken = true;
            }
            while (true)
            {
                if (shutdown.stop_requested() || cancel.stop_requested())
                {
                    const std::string why = shutdown.stop_requested()
                        ? "the server stopped before phase \"" + phase.name + "\" finished; resume continues there"
                        : "cancelled while running; resume continues at phase \"" + phase.name + "\"";
                    auto moved = queue_.submit([job_id, why](Database& db) { return transition_job(db, job_id, {"running"}, "interrupted", why); }).get();
                    if (!moved)
                    {
                        log("job " + job_id + ": could not record the stop: " + moved.error().message);
                    }
                    log("job " + job_id + ": interrupted at phase \"" + phase.name + "\" cursor \"" + cursor + "\"");
                    return;
                }
                if (hooks_.before_batch && !hooks_.before_batch(job_id, phase.name, cursor))
                {
                    log("job " + job_id + ": abandoned before a batch of phase \"" + phase.name + "\" (test seam)");
                    return;
                }
                const bool last_phase = index + 1 == phases.size();
                const std::string next_phase_name = last_phase ? phase.name : phases[index + 1].name;
                auto batch = queue_
                                 .submit([&phase, &context, &cursor, &next_phase_name, last_phase](
                                             Database& db) -> std::expected<std::optional<std::string>, Error> {
                                     std::optional<std::optional<std::string>> outside;
                                     if (phase.own_transactions)
                                     {
                                         // The batch commits its own work; only the cursor rides below.
                                         auto ran = phase.run_batch(db, context, cursor);
                                         if (!ran)
                                         {
                                             return std::unexpected(ran.error());
                                         }
                                         outside = std::move(*ran);
                                     }
                                     auto transaction = Transaction::begin(db);
                                     if (!transaction)
                                     {
                                         return std::unexpected(transaction.error());
                                     }
                                     auto next = outside ? std::expected<std::optional<std::string>, Error>(std::move(*outside))
                                                         : phase.run_batch(db, context, cursor);
                                     if (!next)
                                     {
                                         return std::unexpected(next.error()); // the destructor rolls the batch back
                                     }
                                     const bool phase_done = !next->has_value();
                                     auto advanced = advance_job_cursor(db, context.job_id, phase_done ? next_phase_name : phase.name,
                                                                        phase_done ? std::string{} : **next, phase_done && last_phase);
                                     if (!advanced)
                                     {
                                         return std::unexpected(advanced.error());
                                     }
                                     if (!*advanced)
                                     {
                                         return std::unexpected(store_error("the job row is no longer running; the batch was rolled back"));
                                     }
                                     if (auto committed = transaction->commit(); !committed)
                                     {
                                         return std::unexpected(committed.error());
                                     }
                                     return next;
                                 })
                                 .get();
                if (!batch)
                {
                    fail("phase \"" + phase.name + "\" at cursor \"" + cursor + "\": " + batch.error().message);
                    return;
                }
                if (!batch->has_value())
                {
                    cursor.clear();
                    break; // the phase is complete; its cursor already points at the next phase
                }
                cursor = **batch;
            }
        }
        if (hooks_.release)
        {
            hooks_.release(job_id);
        }
        log("job " + job_id + " (" + kind->kind + "): done");
        prune_finished_job_copies(job_id);
    }
} // namespace kaarne::Storage
