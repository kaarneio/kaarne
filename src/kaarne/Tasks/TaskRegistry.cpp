// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Tasks/TaskRegistry.hpp"

#include <atomic>
#include <chrono>
#include <format>
#include <random>
#include <sstream>

namespace kaarne::Tasks
{
    namespace
    {
        constexpr std::size_t kMaxStoredErrors = 20;   // files_errored stays an uncapped count regardless
        constexpr std::size_t kMaxStoredWarnings = 20; // files_warned stays an uncapped count regardless

        [[nodiscard]] std::string generate_task_id()
        {
            static thread_local std::mt19937_64 rng{std::random_device{}()};
            std::uniform_int_distribution<std::uint64_t> dist;
            std::ostringstream oss;
            oss << std::hex << dist(rng) << dist(rng);
            return oss.str();
        }

        [[nodiscard]] std::string now_iso()
        {
            const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
            return std::format("{:%Y-%m-%d %H:%M:%S}", now);
        }

        // See TaskRegistry::current_for_crash_diagnostics' own comment —
        // relaxed ordering is enough: this is a best-effort diagnostics
        // pointer read from a handler that already accepts an incomplete
        // answer over a blocked one, never a synchronization point for
        // anything that must observe TaskRegistry's actual contents (those
        // still go through mutex_).
        std::atomic<TaskRegistry*> g_current_for_crash_diagnostics{nullptr};
    } // namespace

    TaskRegistry::TaskRegistry()
    {
        g_current_for_crash_diagnostics.store(this, std::memory_order_relaxed);
    }

    TaskRegistry::~TaskRegistry()
    {
        TaskRegistry* self = this;
        g_current_for_crash_diagnostics.compare_exchange_strong(self, nullptr, std::memory_order_relaxed);
    }

    TaskRegistry* TaskRegistry::current_for_crash_diagnostics()
    {
        return g_current_for_crash_diagnostics.load(std::memory_order_relaxed);
    }

    std::optional<std::vector<TaskRegistry::ListedTask>> TaskRegistry::try_list_active_for_crash() const
    {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock())
        {
            return std::nullopt;
        }
        std::vector<ListedTask> active;
        for (const auto& [id, progress] : tasks_)
        {
            if (progress.status == TaskStatus::Working)
            {
                active.push_back(ListedTask{.id = id, .progress = progress});
            }
        }
        return active;
    }

    std::string TaskRegistry::create_task(
        std::string description, std::size_t files_total, std::optional<std::int64_t> creator_principal_id, std::string kind, std::string repo)
    {
        std::unique_lock lock(mutex_);
        std::string id = generate_task_id();
        TaskProgress progress;
        progress.creator_principal_id = creator_principal_id;
        progress.description = std::move(description);
        progress.kind = std::move(kind);
        progress.repo = std::move(repo);
        progress.files_total = files_total;
        progress.started_at = now_iso();
        // A held repo refuses an index / ingest run before it starts.
        if ((progress.kind == "index" || progress.kind == "ingest") && !progress.repo.empty())
        {
            if (const auto held = holds_.find(progress.repo); held != holds_.end())
            {
                progress.held_by = held->second;
                progress.status = TaskStatus::Failed;
                progress.finished_at = progress.started_at;
                progress.errors.push_back("job " + held->second + " in progress: repo " + progress.repo + " is held until it ends");
            }
        }
        const bool refused = !progress.held_by.empty();
        std::stop_source stop;
        if (refused)
        {
            stop.request_stop();
        }
        const auto listener = listener_;
        TaskLifecycleEvent started{.kind = TaskLifecycleEvent::Kind::Started, .task_id = id, .progress = progress};
        tasks_.emplace(id, std::move(progress));
        stop_sources_.emplace(id, std::move(stop));
        lock.unlock();
        if (!refused && listener && *listener)
        {
            (*listener)(started);
        }
        return id;
    }

    void TaskRegistry::set_lifecycle_listener(TaskLifecycleListener listener)
    {
        auto shared = listener ? std::make_shared<const TaskLifecycleListener>(std::move(listener)) : nullptr;
        std::lock_guard lock(mutex_);
        listener_ = std::move(shared);
    }

    void TaskRegistry::notify_finished(const std::string& task_id, std::unique_lock<std::mutex>& lock)
    {
        const auto listener = listener_;
        const auto it = tasks_.find(task_id);
        if (it == tasks_.end() || !listener || !*listener || !it->second.held_by.empty())
        {
            return;
        }
        TaskLifecycleEvent finished{.kind = TaskLifecycleEvent::Kind::Finished, .task_id = task_id, .progress = it->second};
        lock.unlock();
        (*listener)(finished);
    }

    std::optional<std::string> TaskRegistry::try_hold_repos(const std::string& job_id, const std::vector<std::string>& repos)
    {
        std::lock_guard lock(mutex_);
        for (const auto& repo : repos)
        {
            if (const auto held = holds_.find(repo); held != holds_.end() && held->second != job_id)
            {
                return "job " + held->second;
            }
            for (const auto& [id, progress] : tasks_)
            {
                if (progress.status == TaskStatus::Working && (progress.kind == "index" || progress.kind == "ingest") && progress.repo == repo)
                {
                    return progress.kind + " run " + id;
                }
            }
        }
        for (const auto& repo : repos)
        {
            holds_[repo] = job_id;
        }
        return std::nullopt;
    }

    void TaskRegistry::release_holds(const std::string& job_id)
    {
        std::lock_guard lock(mutex_);
        std::erase_if(holds_, [&job_id](const auto& entry) { return entry.second == job_id; });
    }

    std::optional<std::string> TaskRegistry::holding_job(std::string_view repo) const
    {
        std::lock_guard lock(mutex_);
        if (const auto held = holds_.find(std::string(repo)); held != holds_.end())
        {
            return held->second;
        }
        return std::nullopt;
    }

    std::vector<TaskRegistry::ListedTask> TaskRegistry::list_active() const
    {
        std::lock_guard lock(mutex_);
        std::vector<ListedTask> active;
        for (const auto& [id, progress] : tasks_)
        {
            if (progress.status == TaskStatus::Working)
            {
                active.push_back(ListedTask{.id = id, .progress = progress});
            }
        }
        return active;
    }

    void TaskRegistry::set_current_file(const std::string& task_id, std::string file)
    {
        std::lock_guard lock(mutex_);
        if (auto it = tasks_.find(task_id); it != tasks_.end())
        {
            it->second.current_file = std::move(file);
        }
    }

    void TaskRegistry::record_processed(const std::string& task_id, bool skipped)
    {
        std::lock_guard lock(mutex_);
        if (auto it = tasks_.find(task_id); it != tasks_.end())
        {
            ++it->second.files_processed;
            if (skipped)
            {
                ++it->second.files_skipped;
            }
        }
    }

    void TaskRegistry::record_warning(const std::string& task_id, std::string message)
    {
        std::lock_guard lock(mutex_);
        if (auto it = tasks_.find(task_id); it != tasks_.end())
        {
            ++it->second.files_warned;
            if (it->second.warnings.size() < kMaxStoredWarnings)
            {
                it->second.warnings.push_back(std::move(message));
            }
        }
    }

    void TaskRegistry::record_error(const std::string& task_id, std::string message)
    {
        std::lock_guard lock(mutex_);
        if (auto it = tasks_.find(task_id); it != tasks_.end())
        {
            ++it->second.files_errored;
            if (it->second.errors.size() < kMaxStoredErrors)
            {
                it->second.errors.push_back(std::move(message));
            }
        }
    }

    void TaskRegistry::mark_completed(const std::string& task_id)
    {
        std::unique_lock lock(mutex_);
        if (auto it = tasks_.find(task_id); it != tasks_.end())
        {
            const bool was_working = it->second.status == TaskStatus::Working;
            it->second.status = TaskStatus::Completed;
            it->second.finished_at = now_iso();
            if (was_working)
            {
                notify_finished(task_id, lock);
            }
        }
    }

    void TaskRegistry::mark_failed(const std::string& task_id, std::string message)
    {
        std::unique_lock lock(mutex_);
        if (auto it = tasks_.find(task_id); it != tasks_.end())
        {
            const bool was_working = it->second.status == TaskStatus::Working;
            it->second.status = TaskStatus::Failed;
            it->second.finished_at = now_iso();
            if (it->second.errors.size() < kMaxStoredErrors)
            {
                it->second.errors.push_back(std::move(message));
            }
            if (was_working)
            {
                notify_finished(task_id, lock);
            }
        }
    }

    void TaskRegistry::mark_cancelled(const std::string& task_id)
    {
        std::unique_lock lock(mutex_);
        if (auto it = tasks_.find(task_id); it != tasks_.end())
        {
            const bool was_working = it->second.status == TaskStatus::Working;
            it->second.status = TaskStatus::Cancelled;
            it->second.finished_at = now_iso();
            if (was_working)
            {
                notify_finished(task_id, lock);
            }
        }
    }

    void TaskRegistry::finish(const std::string& task_id)
    {
        std::unique_lock lock(mutex_);
        if (auto it = tasks_.find(task_id); it != tasks_.end())
        {
            auto& progress = it->second;
            const bool was_working = progress.status == TaskStatus::Working;
            if (progress.files_total > 0 && progress.files_errored >= progress.files_total)
            {
                progress.status = TaskStatus::Failed;
            }
            else if (progress.files_errored > 0)
            {
                progress.status = TaskStatus::CompletedWithErrors;
            }
            else if (progress.files_warned > 0)
            {
                progress.status = TaskStatus::CompletedWithWarnings;
            }
            else
            {
                progress.status = TaskStatus::Completed;
            }
            progress.finished_at = now_iso();
            if (was_working)
            {
                notify_finished(task_id, lock);
            }
        }
    }

    void TaskRegistry::request_cancel(const std::string& task_id)
    {
        std::lock_guard lock(mutex_);
        if (auto it = stop_sources_.find(task_id); it != stop_sources_.end())
        {
            it->second.request_stop();
        }
    }

    void TaskRegistry::request_cancel_all()
    {
        std::lock_guard lock(mutex_);
        for (auto& [task_id, progress] : tasks_)
        {
            if (progress.status != TaskStatus::Working)
            {
                continue;
            }
            if (auto it = stop_sources_.find(task_id); it != stop_sources_.end())
            {
                it->second.request_stop();
            }
        }
    }

    std::stop_token TaskRegistry::stop_token_for(const std::string& task_id) const
    {
        std::lock_guard lock(mutex_);
        if (auto it = stop_sources_.find(task_id); it != stop_sources_.end())
        {
            return it->second.get_token();
        }
        return {};
    }

    std::optional<TaskProgress> TaskRegistry::get(const std::string& task_id) const
    {
        std::lock_guard lock(mutex_);
        if (auto it = tasks_.find(task_id); it != tasks_.end())
        {
            return it->second;
        }
        return std::nullopt;
    }
} // namespace kaarne::Tasks
