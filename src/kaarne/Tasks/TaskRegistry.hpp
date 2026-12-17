// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kaarne::Tasks
{
    // `Working` matches the MCP Tasks extension's own vocabulary
    // (a deliberate rename from the original
    // `Running`), cheap now and a straight rename rather than a translation
    // layer if Kaarne ever needs to speak that extension's terms directly.
    enum class TaskStatus
    {
        Working,
        Completed,              // zero errors, zero warnings
        CompletedWithWarnings,  // finished; at least one file degraded (e.g.
                                 // unsupported language, parsed as plain text)
                                 // but nothing outright failed
        CompletedWithErrors,    // finished; at least one real error, but not
                                 // every file failed
        Failed,                 // every file errored (or the walk itself
                                 // failed before any per-file progress)
        Cancelled,
    };

    struct TaskProgress
    {
        TaskStatus status = TaskStatus::Working;
        // nullopt = created by the operator (stdio, or the offline CLI) —
        // same convention as CallContext::principal. The
        // task_status cancel-scoping check compares this against the
        // caller's own CallContext::principal, so a workspace-mate can't
        // cancel someone else's still-running bulk index out from under
        // them; polling status stays open to any authenticated principal
        // (it leaks no more than the taskId itself already does).
        std::optional<std::int64_t> creator_principal_id;
        std::string description;
        // /api/tasks' own two columns, structured rather
        // than parsed back out of `description`'s English. `kind` is
        // "index" (index_directory/kaarne-index) or "ingest" (a commit job);
        // `repo` is the canonical workspace_slug/repo_key the job targets.
        // Both empty-string for a caller that doesn't say (older tests) —
        // the API layer renders that as null, honestly, not a guess.
        std::string kind;
        std::string repo;
        std::size_t files_total = 0;
        std::size_t files_processed = 0;
        std::size_t files_skipped = 0; // extraction-cache hit, or excluded by name
        std::size_t files_warned = 0;  // uncapped count; `warnings` below only stores a bounded sample
        std::size_t files_errored = 0; // uncapped count; `errors` below only stores a bounded sample
        std::string current_file;
        std::vector<std::string> warnings;
        std::vector<std::string> errors;
        std::string started_at;
        std::string finished_at; // empty until a terminal status
        // The job holding this task's repo when
        // create_task refused it (the task is born Failed and never runs);
        // empty for every task that was allowed to start.
        std::string held_by;
    };

    // What the registry tells its listener. A
    // task that create_task refused (held_by set) is never reported: it
    // never ran.
    struct TaskLifecycleEvent
    {
        enum class Kind
        {
            Started,  // create_task returned a Working task
            Finished, // the FIRST move out of Working (finish / mark_*)
        };
        Kind kind = Kind::Started;
        std::string task_id;
        TaskProgress progress; // a snapshot taken under the lock
    };
    using TaskLifecycleListener = std::function<void(const TaskLifecycleEvent&)>;

    // Thread-safe, in-memory-only registry of background task progress —
    // deliberately not persisted to the database: a task is tied to this process's live worker threads, so
    // there's nothing meaningful to resume across a restart that the
    // extraction cache doesn't already give for free at the file level.
    // Owned by Server, long-lived; a background worker thread mutates one
    // task's progress as it runs, task_status's handler reads a snapshot.
    class TaskRegistry
    {
    public:
        // User-provided so construction/destruction can register/unregister
        // `this` as the process's crash-diagnostics registry below — the
        // mutex/unordered_map members already made this class implicitly
        // non-copyable/non-movable, so declaring these changes no behavior
        // beyond that registration.
        TaskRegistry();
        ~TaskRegistry();

        // An "index" or "ingest" task whose `repo` a job holds
        // (try_hold_repos below) is born Failed -- its `held_by` and its one
        // error name the job ("job <id> in progress") -- and is never
        // reported to the listener; callers check get(id)->held_by (or the
        // status) before spawning anything for it.
        [[nodiscard]] std::string create_task(
            std::string description,
            std::size_t files_total,
            std::optional<std::int64_t> creator_principal_id = std::nullopt,
            std::string kind = {},
            std::string repo = {});

        void set_current_file(const std::string& task_id, std::string file);
        void record_processed(const std::string& task_id, bool skipped);
        void record_warning(const std::string& task_id, std::string message);
        void record_error(const std::string& task_id, std::string message);
        // Explicit, unconditional terminal states — for the cases where the
        // caller already knows the answer (e.g. zero files found at all, or
        // the directory walk itself threw before any per-file progress
        // existed to inspect).
        void mark_completed(const std::string& task_id);
        void mark_failed(const std::string& task_id, std::string message);
        void mark_cancelled(const std::string& task_id);
        // The normal end-of-loop case: picks Completed /
        // CompletedWithWarnings / CompletedWithErrors / Failed from the
        // task's own accumulated files_warned/files_errored/files_total —
        // the policy lives here once, rather than being re-derived at every
        // call site that reaches the end of a background job.
        void finish(const std::string& task_id);

        // Cooperative, file-granular cancellation: this only flags intent.
        // The background worker itself decides when it's safe to stop (see
        // Server.cpp's index_directory worker, which checks stop_token_for's
        // token between files, never mid-file) and calls mark_cancelled once
        // it actually has.
        void request_cancel(const std::string& task_id);
        // Called from Server's destructor so a bulk job still running at
        // stdin EOF winds down quickly instead of finishing on its own
        // before background_threads_'s jthreads can be joined.
        void request_cancel_all();
        [[nodiscard]] std::stop_token stop_token_for(const std::string& task_id) const;

        [[nodiscard]] std::optional<TaskProgress> get(const std::string& task_id) const;

        // Every still-Working task, with its id — the
        // /api/tasks "live tasks" list. Terminal tasks are excluded here
        // (the dashboard panel is about what's running now), but stay
        // reachable individually via get()/task_status exactly as before.
        // Snapshot semantics, same as get(): copies taken under the lock,
        // safe to render after it's released.
        struct ListedTask
        {
            std::string id;
            TaskProgress progress;
        };
        [[nodiscard]] std::vector<ListedTask> list_active() const;

        // The start row and the final summary
        // row of a run are written by whoever listens here (Server: the job
        // table, through the WriteQueue). Called OUTSIDE this registry's
        // mutex, on the thread that created / finished the task -- a tool
        // handler (possibly under the dispatch mutex) or a background worker
        // -- so a listener must not block: post, never submit().get().
        // Empty = nobody listens (tests, the offline kaarne-index CLI).
        void set_lifecycle_listener(TaskLifecycleListener listener);

        // repo holds. A job that is about to
        // rewrite a repo's rows holds the repo (by the same name string a
        // task's `repo` carries): while held, create_task refuses an index or
        // ingest task of it. try_hold_repos takes every repo or none: it
        // answers the holder when another job holds one of them, or when an
        // index / ingest task of one is still Working (queued or running) --
        // "job <id>" / "index run <id>" -- and nullopt once taken. Taking a
        // repo this job already holds is not a conflict (resume, the boot
        // re-hold). release_holds drops every repo `job_id` holds.
        [[nodiscard]] std::optional<std::string> try_hold_repos(const std::string& job_id, const std::vector<std::string>& repos);
        void release_holds(const std::string& job_id);
        [[nodiscard]] std::optional<std::string> holding_job(std::string_view repo) const;

        // Crash diagnostics (main.cpp's terminate/SIGABRT/SEH handlers):
        // advisory pointer to whichever TaskRegistry is currently live, so
        // a free function with no way to reach Server's members can still
        // ask "what was running?" Exactly one Server is normally alive; if
        // a second ever were (tests constructing several), the most
        // recently constructed one wins, and a destructing registry only
        // clears the slot if it's still the one pointed to — it never
        // clobbers a still-live sibling's registration.
        [[nodiscard]] static TaskRegistry* current_for_crash_diagnostics();

        // Best-effort, non-blocking snapshot for crash handlers: an
        // ordinary lock() here could hang forever if the crashing thread
        // (or any other) already holds mutex_ when the process goes down —
        // nullopt on contention instead of waiting, same "half a clue beats
        // a hang" reasoning as main.cpp's write_crash_line.
        [[nodiscard]] std::optional<std::vector<ListedTask>> try_list_active_for_crash() const;

    private:
        // The listener call for a task that just left Working, made after the lock is released.
        void notify_finished(const std::string& task_id, std::unique_lock<std::mutex>& lock);

        mutable std::mutex mutex_;
        std::unordered_map<std::string, TaskProgress> tasks_;
        std::unordered_map<std::string, std::stop_source> stop_sources_;
        std::shared_ptr<const TaskLifecycleListener> listener_;
        std::unordered_map<std::string, std::string> holds_; // repo -> job id
    };
} // namespace kaarne::Tasks
