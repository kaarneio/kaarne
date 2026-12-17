// SPDX-License-Identifier: AGPL-3.0-or-later
// The routes over the job table
// (Storage/JobStore, schema v141):
//
//   GET  /api/jobs/list         running jobs and history, newest first:
//                               ?status=a,b &kind= &source=task|runner
//                               &limit= (1..200, default 50) &offset=
//                               -> {jobs: [row], limit, offset, hasMore}
//   GET  /api/jobs/:id          one job: the row plus params, report and,
//                               for a run of THIS process still working,
//                               its live progress -> {job}
//   POST /api/jobs/:id/cancel   a run of this process: its cancel is
//                               requested (it stops between files); a
//                               phased job: JobRunner::cancel -> {job,
//                               accepted, refusal?}
//   POST /api/jobs/:id/confirm  {expectedCount}: JobRunner::confirm, the
//                               reclaim protocol (a changed count refuses)
//   POST /api/jobs/:id/resume   JobRunner::resume
//
// GET /api/jobs (ApiRoutes.cpp) keeps its old shape -- the array of running
// TaskRegistry runs the existing pages read. The /api/events stream carries a
// "job" event (an id only) whenever a row moves (ApiRoutes.cpp,
// event_stream_collect_updates).
//
// Auth: any bearer principal reads a job's identity, kind, status and timing
// (the same floor GET /api/jobs has always had: jobs are instance-wide). The
// DETAILS -- params, report and every field derived from them (description,
// repos, expectedCount, cursor, backupPath, error, ownerPid, the live file and
// samples) -- go only to the job's creator and to admins:
// a report can hold the titles and links of
// a workspace the reader cannot see. For anyone else those keys are ABSENT (not
// null) and the row carries "restricted": true. Confirm and resume are admin only, and so is
// cancel -- except a TaskRegistry run, which its own creator may cancel too
// (the rule for index(action="cancel")). A refusal is 409 with
// the job as it stands. A device token is not on the device allowlist
// (DeviceRoutes.hpp) and is refused before this code.
//
// Lock discipline: the handlers run under dispatch_mutex_ (the wrapper below);
// every JobRunner call waits on the WriteQueue, so it runs inside
// unlock_dispatch_for_slow_io(). Reads go through db() under the lock, like
// every other route.

#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Storage/JobStore.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp
{
    namespace
    {
        void write_job_error(httplib::Response& res, int status, std::string_view code, std::string_view message)
        {
            res.status = status;
            res.set_content(nlohmann::json{{"error", {{"code", code}, {"message", message}}}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
                            "application/json");
        }

        // "YYYY-MM-DD HH:MM:SS" (stored, UTC) -> "YYYY-MM-DDTHH:MM:SSZ"; empty -> null.
        [[nodiscard]] nlohmann::json job_iso_or_null(std::string stored)
        {
            if (stored.empty())
            {
                return nullptr;
            }
            if (auto space = stored.find(' '); space != std::string::npos)
            {
                stored[space] = 'T';
            }
            if (!stored.ends_with('Z'))
            {
                stored += 'Z';
            }
            return stored;
        }

        [[nodiscard]] nlohmann::json parsed_or_null(const std::string& text)
        {
            if (text.empty())
            {
                return nullptr;
            }
            auto parsed = nlohmann::json::parse(text, nullptr, false);
            return parsed.is_discarded() ? nlohmann::json(text) : parsed;
        }

        [[nodiscard]] nlohmann::json text_or_null(const std::string& text)
        {
            return text.empty() ? nlohmann::json(nullptr) : nlohmann::json(text);
        }

        [[nodiscard]] std::string_view task_status_name(Tasks::TaskStatus status)
        {
            switch (status)
            {
            case Tasks::TaskStatus::Working:
                return "working";
            case Tasks::TaskStatus::Completed:
                return "completed";
            case Tasks::TaskStatus::CompletedWithWarnings:
                return "completed_with_warnings";
            case Tasks::TaskStatus::CompletedWithErrors:
                return "completed_with_errors";
            case Tasks::TaskStatus::Failed:
                return "failed";
            case Tasks::TaskStatus::Cancelled:
                return "cancelled";
            }
            return "unknown";
        }

        // The creator or an admin sees a job's details. created_by is "principal:<id>" | "operator" | "".
        [[nodiscard]] bool job_details_visible(const Storage::AuthenticatedPrincipal& principal, const Storage::JobRow& row)
        {
            return principal.is_admin || row.created_by == "principal:" + std::to_string(principal.principal_id);
        }

        // The JSON of one row. `full` adds params and report (the detail view);
        // `live` is this process's registry entry of a task row, when it has one.
        // `details` false (the reader is neither the creator nor an admin) leaves out every field that holds or is
        // derived from params and report: only identity, kind, status and timing remain.
        [[nodiscard]] nlohmann::json job_json(const Storage::JobRow& row, bool full, const std::optional<Tasks::TaskProgress>& live, bool details)
        {
            nlohmann::json json{
                {"id", row.job_id},
                {"kind", row.kind},
                {"source", row.source},
                {"status", row.status},
                {"phase", text_or_null(row.phase)},
                {"batches", row.batches},
                {"createdBy", text_or_null(row.created_by)},
                {"createdAt", job_iso_or_null(row.created_at)},
                {"startedAt", job_iso_or_null(row.started_at)},
                {"finishedAt", job_iso_or_null(row.finished_at)},
                {"updatedAt", job_iso_or_null(row.updated_at)},
                {"warningCount", row.warning_count},
                {"errorCount", row.error_count},
                {"holding", row.source == "runner" && Storage::job_status_holds(row.status)},
                {"resumable", row.source == "runner" && (row.status == "prepared" || row.status == "interrupted" || row.status == "failed")},
                {"live", nullptr},
            };
            if (details)
            {
                json["description"] = text_or_null(row.description);
                json["repos"] = row.repos;
                json["expectedCount"] = row.expected_count ? nlohmann::json(*row.expected_count) : nlohmann::json(nullptr);
                json["cursor"] = text_or_null(row.phase_cursor);
                json["backupPath"] = text_or_null(row.backup_path);
                json["error"] = text_or_null(row.error);
                json["ownerPid"] = row.owner_pid ? nlohmann::json(*row.owner_pid) : nlohmann::json(nullptr);
            }
            else
            {
                json["restricted"] = true;
            }
            if (full && details)
            {
                json["params"] = parsed_or_null(row.params_json);
                json["report"] = parsed_or_null(row.report_json);
            }
            if (live)
            {
                const double progress = live->files_total > 0 ? static_cast<double>(live->files_processed) / static_cast<double>(live->files_total) : 0.0;
                nlohmann::json live_json{
                    {"state", task_status_name(live->status)},
                    {"filesTotal", live->files_total},
                    {"filesProcessed", live->files_processed},
                    {"filesSkipped", live->files_skipped},
                    {"filesWarned", live->files_warned},
                    {"filesErrored", live->files_errored},
                    {"progress", progress},
                };
                if (details)
                {
                    live_json["currentFile"] = text_or_null(live->current_file);
                }
                if (full && details)
                {
                    live_json["warnings"] = live->warnings;
                    live_json["errors"] = live->errors;
                }
                json["live"] = std::move(live_json);
            }
            return json;
        }

        [[nodiscard]] std::optional<int> int_param(const httplib::Request& req, const char* name)
        {
            if (!req.has_param(name))
            {
                return std::nullopt;
            }
            const std::string text = req.get_param_value(name);
            int value = 0;
            const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (ec != std::errc{} || end != text.data() + text.size())
            {
                return std::nullopt;
            }
            return value;
        }

        [[nodiscard]] std::vector<std::string> split_commas(const std::string& text)
        {
            std::vector<std::string> parts;
            std::size_t start = 0;
            while (start <= text.size())
            {
                const std::size_t comma = text.find(',', start);
                const std::string part = text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!part.empty())
                {
                    parts.push_back(part);
                }
                if (comma == std::string::npos)
                {
                    break;
                }
                start = comma + 1;
            }
            return parts;
        }

        constexpr int kJobListDefaultLimit = 50;
        constexpr int kJobListMaxLimit = 200;
    } // namespace

    void Server::register_job_routes(RouteRecorder& http)
    {
        // Same wrapper as WakeRoutes.cpp's wake_authed / ApiRoutes.cpp's authed.
        const auto job_authed = [this](auto body) {
            return [this, body](const httplib::Request& req, httplib::Response& res) {
                const ScopedMutexHoldTimer db_lock(*dispatch_mutex_, "HTTP " + req.path, dispatch_holder_.get());
                auto principal = authenticate_api_bearer(db(), req, res);
                if (!principal)
                {
                    return;
                }
                if (principal->device)
                {
                    record_device_use(*principal, req);
                }
                body(*principal, req, res);
            };
        };

        // This process's registry entry of a task row (a run of another Kaarne process has none here).
        const auto live_of = [this](const Storage::JobRow& row) -> std::optional<Tasks::TaskProgress> {
            if (row.source != "task")
            {
                return std::nullopt;
            }
            return task_registry_->get(row.job_id);
        };

        // Registered BEFORE /api/jobs/:id: httplib matches in registration order, and ":id" would take "list".
        http.Get("/api/jobs/list", job_authed([this, live_of](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req, httplib::Response& res) {
            Storage::JobListFilter filter;
            if (req.has_param("status"))
            {
                filter.statuses = split_commas(req.get_param_value("status"));
                for (const auto& status : filter.statuses)
                {
                    if (!Storage::is_job_status(status))
                    {
                        write_job_error(res, 400, "invalid_params", "unknown status \"" + status + "\"");
                        return;
                    }
                }
            }
            filter.kind = req.has_param("kind") ? req.get_param_value("kind") : std::string{};
            filter.source = req.has_param("source") ? req.get_param_value("source") : std::string{};
            if (!filter.source.empty() && filter.source != "task" && filter.source != "runner")
            {
                write_job_error(res, 400, "invalid_params", "source must be task or runner");
                return;
            }
            const auto limit = int_param(req, "limit");
            const auto offset = int_param(req, "offset");
            if ((req.has_param("limit") && (!limit || *limit < 1 || *limit > kJobListMaxLimit)) || (req.has_param("offset") && (!offset || *offset < 0)))
            {
                write_job_error(res, 400, "invalid_params", "limit must be 1.." + std::to_string(kJobListMaxLimit) + " and offset >= 0");
                return;
            }
            filter.limit = limit.value_or(kJobListDefaultLimit) + 1; // one more than asked: hasMore
            filter.offset = offset.value_or(0);
            auto rows = Storage::list_jobs(db(), filter);
            if (!rows)
            {
                write_job_error(res, 500, "internal", rows.error().message);
                return;
            }
            const int wanted = limit.value_or(kJobListDefaultLimit);
            const bool has_more = static_cast<int>(rows->size()) > wanted;
            nlohmann::json jobs = nlohmann::json::array();
            for (int i = 0; i < std::min(wanted, static_cast<int>(rows->size())); ++i)
            {
                const auto& row = (*rows)[static_cast<std::size_t>(i)];
                jobs.push_back(job_json(row, false, live_of(row), job_details_visible(principal, row)));
            }
            res.set_content(nlohmann::json{{"jobs", std::move(jobs)}, {"limit", wanted}, {"offset", filter.offset}, {"hasMore", has_more}}.dump(),
                            "application/json");
        }));

        http.Get("/api/jobs/:id", job_authed([this, live_of](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req, httplib::Response& res) {
            auto row = Storage::get_job(db(), req.path_params.at("id"));
            if (!row)
            {
                write_job_error(res, 500, "internal", row.error().message);
                return;
            }
            if (!row->has_value())
            {
                write_job_error(res, 404, "not_found", "No such job.");
                return;
            }
            res.set_content(nlohmann::json{{"job", job_json(**row, true, live_of(**row), job_details_visible(principal, **row))}}.dump(), "application/json");
        }));

        // The answer of a JobRunner action: 200 {job, accepted: true}, or 409 {error, job, accepted: false}.
        const auto write_action = [live_of](httplib::Response& res, const Storage::JobAction& action) {
            nlohmann::json body{{"accepted", action.accepted}, {"job", job_json(action.row, true, live_of(action.row), true)}}; // only an admin or the creator of a run gets here
            if (!action.accepted)
            {
                res.status = 409;
                body["error"] = {{"code", "refused"}, {"message", action.refusal}};
            }
            res.set_content(body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
        };

        // The row, or the response written (404 / 500) and nullopt.
        const auto read_job = [this](const httplib::Request& req, httplib::Response& res) -> std::optional<Storage::JobRow> {
            auto row = Storage::get_job(db(), req.path_params.at("id"));
            if (!row)
            {
                write_job_error(res, 500, "internal", row.error().message);
                return std::nullopt;
            }
            if (!row->has_value())
            {
                write_job_error(res, 404, "not_found", "No such job.");
                return std::nullopt;
            }
            return **row;
        };

        http.Post("/api/jobs/:id/cancel",
                  job_authed([this, read_job, write_action, live_of](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                                                                    httplib::Response& res) {
                      const auto row = read_job(req, res);
                      if (!row)
                      {
                          return;
                      }
                      if (row->source == "task")
                      {
                          const auto live = task_registry_->get(row->job_id);
                          const bool creator = live && live->creator_principal_id && *live->creator_principal_id == principal.principal_id;
                          if (!principal.is_admin && !creator)
                          {
                              write_job_error(res, 403, "forbidden", "Only an admin or the principal who started this run may cancel it.");
                              return;
                          }
                          Storage::JobAction action{.accepted = false, .refusal = {}, .row = *row};
                          if (!live)
                          {
                              action.refusal = row->status == "running"
                                  ? "this run belongs to another Kaarne process" +
                                        (row->owner_pid ? " (pid " + std::to_string(*row->owner_pid) + ")" : std::string{}) + "; cancel it there"
                                  : "job " + row->job_id + " is " + row->status + " and cannot be cancelled";
                          }
                          else if (live->status != Tasks::TaskStatus::Working)
                          {
                              action.refusal = "job " + row->job_id + " has already ended (" + std::string(task_status_name(live->status)) + ")";
                          }
                          else
                          {
                              task_registry_->request_cancel(row->job_id); // the worker stops between files and records 'cancelled'
                              action.accepted = true;
                          }
                          write_action(res, action);
                          return;
                      }
                      if (!principal.is_admin)
                      {
                          write_job_error(res, 403, "forbidden", "Only an admin may cancel a phased job.");
                          return;
                      }
                      if (!job_runner_)
                      {
                          write_job_error(res, 503, "unavailable", "This server runs no job runner.");
                          return;
                      }
                      auto action = [&] {
                          const auto unlocked = unlock_dispatch_for_slow_io();
                          return job_runner_->cancel(row->job_id);
                      }();
                      if (!action)
                      {
                          write_job_error(res, 500, "internal", action.error().message);
                          return;
                      }
                      write_action(res, *action);
                  }));

        http.Post("/api/jobs/:id/confirm",
                  job_authed([this, read_job, write_action](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                                                            httplib::Response& res) {
                      if (!principal.is_admin)
                      {
                          write_job_error(res, 403, "forbidden", "Only an admin may confirm a job.");
                          return;
                      }
                      auto body = nlohmann::json::parse(req.body, nullptr, false);
                      if (body.is_discarded() || !body.is_object() || !body.contains("expectedCount") || !body.at("expectedCount").is_number_integer())
                      {
                          write_job_error(res, 400, "invalid_params",
                                          "expectedCount (an integer) is required: the count the job's dry run reported -- read it from GET /api/jobs/:id");
                          return;
                      }
                      const auto row = read_job(req, res);
                      if (!row)
                      {
                          return;
                      }
                      const std::int64_t expected = body.at("expectedCount").get<std::int64_t>();
                      if (!job_runner_)
                      {
                          write_job_error(res, 503, "unavailable", "This server runs no job runner.");
                          return;
                      }
                      auto action = [&] {
                          const auto unlocked = unlock_dispatch_for_slow_io();
                          return job_runner_->confirm(row->job_id, expected);
                      }();
                      if (!action)
                      {
                          write_job_error(res, 500, "internal", action.error().message);
                          return;
                      }
                      write_action(res, *action);
                  }));

        http.Post("/api/jobs/:id/resume",
                  job_authed([this, read_job, write_action](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                                                           httplib::Response& res) {
                      if (!principal.is_admin)
                      {
                          write_job_error(res, 403, "forbidden", "Only an admin may resume a job.");
                          return;
                      }
                      const auto row = read_job(req, res);
                      if (!row)
                      {
                          return;
                      }
                      if (!job_runner_)
                      {
                          write_job_error(res, 503, "unavailable", "This server runs no job runner.");
                          return;
                      }
                      auto action = [&] {
                          const auto unlocked = unlock_dispatch_for_slow_io();
                          return job_runner_->resume(row->job_id);
                      }();
                      if (!action)
                      {
                          write_job_error(res, 500, "internal", action.error().message);
                          return;
                      }
                      write_action(res, *action);
                  }));
    }

    Storage::JobRunner* Server::job_runner()
    {
        return job_runner_.get();
    }
} // namespace kaarne::Mcp
