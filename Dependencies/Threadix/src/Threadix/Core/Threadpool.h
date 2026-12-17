// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <Threadix/Core/Core.h>
#include <Threadix/Core/enums/Types.h>
#include <Threadix/Core/Error.h>
#include <Threadix/Core/Fence.h>
#include <Threadix/Core/Stats.h>
#include <Threadix/Core/Structures/Specs.h>
#include <Threadix/Core/Thread.h>

//------ Standard -------->
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <iostream>
#include <future>
#include <mutex>
#include <vector>
#include <thread>
#include <queue>
#include <array>



namespace Threadix {

    class Threadpool;

    //Which pool/slot the current thread is a worker of (nullptr pool = not a pool worker).
    //Namespace scope on purpose: GCC late-parses default member initializers of a NESTED
    //class until the enclosing class completes, so an in-class static inline member of
    //such a type cannot be defined (works on MSVC, hard error on GCC).
    struct PoolWorkerSlot {
        Threadpool* pool = nullptr;
        sizet index = 0;
    };
    inline thread_local PoolWorkerSlot t_pool_worker_slot;


    class Threadpool {

        //--------------- Ctor,Dtor,Etc ---------------->
    public:
        explicit Threadpool(TaskWorkerSpecs specs) { m_data.specs = std::move(specs); }; //TODO flags to set task type active or not. maybe even a flag to say if task is of single thread..


        ~Threadpool() { stop(); };

        //Task alias lives in enums/Types.h (move_only_function)
        void worker_thread_fn(BaseThread *th, sizet slot = SIZE_MAX) {

            const auto type = th->get_type();

            if (type == EThreadType::Async)
                t_pool_worker_slot = PoolWorkerSlot{this, slot}; //enables local-deque routing for nested spawns

            while (true) {

                Task task;

                if (type == EThreadType::Async) {

                    if (!th->is_active())
                        break;

                    bool have_task = false;

                    //1. Own local deque first — newest task (LIFO, cache-warm nested spawns).
                    {
                        auto& local = *m_local_deques[slot];
                        std::unique_lock<std::mutex> lock{local.mutex};
                        if (!local.tasks.empty()) {
                            task = std::move(local.tasks.back());
                            local.tasks.pop_back();
                            m_local_pending.fetch_sub(1, std::memory_order_acq_rel);
                            have_task = true;
                        }
                    }

                    //2. Shared priority queues (external submissions).
                    if (!have_task) {
                        std::unique_lock<std::mutex> lock{m_mutex};
                        if (!queues_empty()) {
                            task = pop_highest();
                            have_task = true;
                        }
                    }

                    //3. Steal the OLDEST task from a sibling's deque (FIFO end — least
                    //   cache-relevant to the victim, most likely a big work root).
                    if (!have_task) {
                        for (sizet victim = 0; victim < m_local_deques.size(); ++victim) {

                            if (victim == slot)
                                continue;

                            auto& other = *m_local_deques[victim];
                            std::unique_lock<std::mutex> lock{other.mutex};
                            if (!other.tasks.empty()) {
                                task = std::move(other.tasks.front());
                                other.tasks.pop_front();
                                m_local_pending.fetch_sub(1, std::memory_order_acq_rel);
                                have_task = true;
                                break;
                            }
                        }
                    }

                    if (have_task) {
                        run_timed(task);
                        continue;
                    }

                    //4. Nothing anywhere: sleep until shared work, local work, or shutdown.
                    {
                        std::unique_lock<std::mutex> lock{m_mutex};
                        m_conds.wait(lock, [this]() {
                            return !m_active || !queues_empty() || m_local_pending.load(std::memory_order_acquire) > 0;
                        });

                        if (!m_active)
                            break;
                    }

                    continue;
                }

                //Fake thread: drain everything queued so far. The task itself runs OUTSIDE the
                //lock so a task may enqueue back into this pool without deadlocking.
                while (true) {

                    {
                        std::unique_lock<std::mutex> lock{m_mutex};

                        if (queues_empty())
                            break;

                        task = pop_highest();
                    }

                    run_timed(task);
                }

                break;


            }


        }

        void update() {

            //m_tasks_counts.fill(0);

            if (!m_active)
                return;

            for (const auto &thread: m_pool) {

                if (thread->get_type() == EThreadType::NonAsync)
                    thread->work();

            }

        }

        void enqueue(Task fn, ETaskType /*type*/, ETaskAffinity aff = ETaskAffinity::Low) {

            m_enqueued.fetch_add(1, std::memory_order_acq_rel); //count BEFORE push: drain() snapshots this

            //Worker-spawned task -> own local deque (LIFO, stealable by idle siblings).
            //Affinity is intentionally ignored for nested spawns — locality IS the priority.
            const auto slot = t_pool_worker_slot;
            if (slot.pool == this && slot.index < m_local_deques.size()) {

                {
                    auto& local = *m_local_deques[slot.index];
                    std::unique_lock<std::mutex> lock{local.mutex};
                    local.tasks.push_back(std::move(fn));
                }

                m_local_pending.fetch_add(1, std::memory_order_acq_rel);
                m_conds.notify_one(); //an idle sibling may wake to steal
                return;
            }

            {
                std::unique_lock<std::mutex> lock{m_mutex};
                m_queues[static_cast<sizet>(aff)].emplace(std::move(fn));
            }

            m_conds.notify_one();
        }

        /*! @brief Burst submission: one lock, ONE notify_all — all workers start together
         *         instead of being woken serially by N notify_one calls (hot-loop tax).
         *         Worker-spawned bursts route to the local deque like single enqueues. */
        void enqueue_bulk(std::vector<Task> tasks, ETaskType /*type*/, ETaskAffinity aff = ETaskAffinity::Low) {

            if (tasks.empty())
                return;

            m_enqueued.fetch_add(tasks.size(), std::memory_order_acq_rel);

            const auto slot = t_pool_worker_slot;
            if (slot.pool == this && slot.index < m_local_deques.size()) {

                {
                    auto& local = *m_local_deques[slot.index];
                    std::unique_lock<std::mutex> lock{local.mutex};
                    for (auto& task : tasks)
                        local.tasks.push_back(std::move(task));
                }

                m_local_pending.fetch_add(tasks.size(), std::memory_order_acq_rel);
                m_conds.notify_all(); //idle siblings wake to steal
                return;
            }

            {
                std::unique_lock<std::mutex> lock{m_mutex};
                for (auto& task : tasks)
                    m_queues[static_cast<sizet>(aff)].emplace(std::move(task));
            }

            m_conds.notify_all();
        }

        /*! @brief Work-assist hook: pops ONE queued task and runs it on the CALLING thread.
         *         Checks the shared queues first, then steals from worker deques.
         *         Returns false when nothing was pending. Completion accounting stays correct. */
        bool try_execute_one() {

            Task task;
            bool have_task = false;

            {
                std::unique_lock<std::mutex> lock{m_mutex};
                if (!queues_empty()) {
                    task = pop_highest();
                    have_task = true;
                }
            }

            if (!have_task) {
                for (auto& deque_ptr : m_local_deques) {

                    auto& local = *deque_ptr;
                    std::unique_lock<std::mutex> lock{local.mutex};
                    if (!local.tasks.empty()) {
                        task = std::move(local.tasks.front());
                        local.tasks.pop_front();
                        m_local_pending.fetch_sub(1, std::memory_order_acq_rel);
                        have_task = true;
                        break;
                    }
                }
            }

            if (!have_task)
                return false;

            run_timed(task);
            return true;
        }

        /*! @brief Lifetime counters snapshot for HUD/profiling. */
        _NODISCARD WorkerStats stats() const {

            WorkerStats out;
            out.enqueued = m_enqueued.load(std::memory_order_relaxed);
            out.completed = m_completed.value();
            out.pending = out.enqueued >= out.completed ? out.enqueued - out.completed : 0;
            out.busy_nanos = m_busy_nanos.load(std::memory_order_relaxed);
            out.thread_count = m_data.specs.thread_type == EThreadType::Async ? static_cast<uint32>(m_pool.size()) : 0;
            return out;
        }

        /*! @brief Blocks until the pool is QUIESCENT: every task completed, including
         *         tasks spawned BY tasks while draining (fork-join safe). Non-async
         *         pool: pumps the queue right here on the calling thread.
         *  @warning Call before stop() — draining a stopped pool with a backlog hangs. */
        void drain() {

            if (m_data.specs.thread_type == EThreadType::NonAsync) {
                update(); //fake drain loop empties the queue synchronously
                return;
            }

            //Snapshot-wait alone is not enough: a draining task may enqueue MORE work
            //(nested spawns into local deques). Loop until no new submissions observed.
            for (;;) {
                const auto target = m_enqueued.load(std::memory_order_acquire);
                m_completed.wait(target);
                if (m_enqueued.load(std::memory_order_acquire) == target)
                    return;
            }
        }

        void start() {

            for (auto& queue : m_queues)
                queue = {};

            m_active = true;

            if (m_data.specs.thread_type == EThreadType::Async) {

                m_local_deques.clear();
                for (uint32 i = 0; i < m_data.specs.desired_workers; ++i)
                    m_local_deques.push_back(make_unique<LocalDeque>());
                m_local_pending.store(0, std::memory_order_relaxed);

                for (uint32 i = 0; i < m_data.specs.desired_workers; ++i) {
                    m_pool.push_back(make_ref<Thread>(m_data.specs.name + std::to_string(i)));
                }

                for (sizet i = 0; i < m_pool.size(); ++i) {
                    m_pool[i]->work_on([this, i](BaseThread *thread) { worker_thread_fn(thread, i); });
                }

            }
            else {

                //Non-async pool: a FakeThread whose work() (driven by update()) drains the queue
                //on the caller's thread. Must be a FakeThread with the worker fn installed — a
                //bare Thread here reports async and never runs, so tasks would queue forever.
                auto fake = make_ref<FakeThread>("Fake_" + m_data.specs.name);
                fake->work_on([this](BaseThread *thread) { worker_thread_fn(thread); });
                m_pool.push_back(std::move(fake));
            }


        }

        void stop() {

            {
                std::unique_lock<std::mutex> lock{m_mutex};
                m_active = false;
                for (const auto &thread: m_pool) {
                    thread->terminate();
                }

            }

            m_conds.notify_all();

            //Joins all jthreads (in ~Thread) while the pool's mutex/cond are still alive —
            //without this a worker could wake on already-destroyed members during teardown.
            m_pool.clear();

        };

    private:

        //Call with m_mutex held.
        _NODISCARD bool queues_empty() const {
            return m_queues[2].empty() && m_queues[1].empty() && m_queues[0].empty();
        }

        //Call with m_mutex held, after a !queues_empty() check. High drains before Medium before Low.
        _NODISCARD Task pop_highest() {

            for (int priority = 2; priority >= 0; --priority) {

                auto& queue = m_queues[priority];
                if (queue.empty())
                    continue;

                auto task = std::move(queue.front());
                queue.pop();
                return task;
            }

            return {};
        }

        //Guarded execution + busy-time accounting + completion fence, in one place.
        void run_timed(Task& task) {

            const auto start_time = std::chrono::steady_clock::now();
            run_guarded(task);
            m_busy_nanos.fetch_add(static_cast<uint64>((std::chrono::steady_clock::now() - start_time).count()), std::memory_order_relaxed);
            m_completed.signal();
        }

        struct ImplData {
            TaskWorkerSpecs specs;
        } m_data;

        //Per-worker stealing deque: owner pushes/pops the BACK (LIFO), thieves take the
        //FRONT (FIFO). Fine-grained lock per deque — correct first; lock-free Chase-Lev
        //is a drop-in upgrade later if contention ever shows in lane_stats.
        struct LocalDeque {
            std::mutex mutex;
            std::deque<Task> tasks;
        };

        std::vector<Ref<BaseThread>> m_pool{};
        std::vector<Unique<LocalDeque>> m_local_deques;
        std::atomic<sizet> m_local_pending = 0; //tasks across all local deques (condvar predicate)
        std::array<std::queue<Task>, 3> m_queues; //indexed by ETaskAffinity: Low, Medium, High
        std::mutex m_mutex;
        std::condition_variable m_conds;
        std::atomic<bool> m_active = false;

        std::atomic<uint64> m_enqueued = 0; //lifetime totals: drain() waits until
        Fence m_completed;                  //completed catches up to a snapshot of enqueued
        std::atomic<uint64> m_busy_nanos = 0;

        //---------------- Comments ---------------->
        //TODO implement affinity into tasks.
        //Was the idea to turn all of these into separate threadpools so it can be used as standalone without using module. or if using module having multiple pools.

    };
}