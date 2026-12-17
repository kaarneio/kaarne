// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <Threadix/Core/Core.h>
#include <Threadix/Core/enums/Types.h>
//------ Standard -------->
#include <array>
#include <string>
#include <utility>

namespace Threadix {

    /*!
     * @brief Individual specs for each worker.
     * @note Workers might have less threads due to averaging pool thread counts. if avg is more than desired. desired is returned and avg recalculated.
     */
    struct TaskWorkerSpecs {
        TaskWorkerSpecs() = default;

        TaskWorkerSpecs(EThreadType desired_thread_type, uint32 _desired_workers) : type(_desired_workers > 1 ?  EWorkerType::Threadpool : EWorkerType::Thread), thread_type(desired_thread_type), desired_workers(_desired_workers), m_valid(true) {};
        TaskWorkerSpecs(EThreadType desired_thread_type, EWorkerType worker,  uint32 _desired_workers) : type(worker), thread_type(desired_thread_type), desired_workers(_desired_workers), m_valid(true) {};
        EWorkerType type;
        EThreadType thread_type;
        std::string name; //TODO implement.

        /* Used only if the worker type is of Threadpool & thread Type is async */
        uint32 desired_workers = 1;
        bool deferred_init = false; //TODO not used atm due to some complications.

        /* Fiber lanes only (EWorkerType::Fiber). */
        uint32 fiber_count = 64;
        sizet fiber_stack_size = 64 * 1024;

        /* Which lane this worker serves — stamped by ThreadingModule during creation so
           workers can consult their OWN lane toggle (fiber submit inline fallback). */
        ETaskType lane = ETaskType::Main;

        _NODISCARD bool is_valid() const { return m_valid; };

    private:

        bool m_valid = false;

    };

    enum class EThreadpoolWeight {
        Ordered,                    //prioritizes indexes AKA T1, T2, Tn+   ... Lower T means higher priority   - Automatic Distribution ignores any explicit set values.
        ROrdered,                  //prioritizes indexes AKA T10, T9, Tn-  ... Higher T means higher priority  - Automatic Distribution ignores any explicit set values.
        Average,                    //averages all threadpool worker counts.
        Explicit,                   //preserves desired worker count even if hw threads are not enough. Advanced usage. Use only when you know your exact target hardware.
        ExplicitAverage,           //tries to preserve desired worker count with averaging leftovers if explicit amount is more than what we got.
        ExplicitOrdered,           //tries to preserve desired worker count with averaging leftovers in T1 + n order if explicit amount is more than what we got.
        ExplicitROrdered          //tries to preserve desired worker count with averaging leftovers in T10 - n order if explicit amount is more than what we got.
    };

    /*!
     * @brief desired specifications that the thread module attempts to use when creating workers.
     * */
    struct ThreadingModuleSpecs {

        //if I want to have none in place with not setting any extra vars like active = false on default we must use pointers..
        std::array<TaskWorkerSpecs, c_max_task_types> task_worker_specs_arr{};
        //TODO bool assign_auto = false;

        EThreadpoolWeight weight = EThreadpoolWeight::ExplicitOrdered;
        //use to increase amount of threads created in threadpools.
        uint8 software_threads_multip = 1;

        /* Initial state of the runtime threading toggle (ThreadingModule::set_threading_enabled).
           When false, all async* helpers run their tasks inline on the calling thread. */
        bool start_threading_enabled = true;

        void add(ETaskType type, EThreadType thread_type, uint32 desired_workers = 1) {
            task_worker_specs_arr[static_cast<uint32>(type)] = TaskWorkerSpecs(thread_type, desired_workers);
        }

        void add_threadpool(ETaskType type, EThreadType thread_type = EThreadType::Async, uint32 explicit_worker_count = 0) {
            task_worker_specs_arr[static_cast<uint32>(type)] = TaskWorkerSpecs(thread_type, EWorkerType::Threadpool, explicit_worker_count);
        }

        void add_thread(ETaskType type, EThreadType thread_type = EThreadType::Async) {
            task_worker_specs_arr[static_cast<uint32>(type)] = TaskWorkerSpecs(thread_type, EWorkerType::Thread, 1);
        }

        /*! @brief Fiber-scheduled job lane: `workers` OS threads run jobs on a pool of
         *         `fibers` cooperatively-scheduled fibers. Jobs may wait on JobCounters
         *         mid-task — the fiber parks and the thread runs OTHER jobs meanwhile. */
        void add_fiber_pool(ETaskType type, uint32 workers, uint32 fibers = 64, sizet stack_size = 64 * 1024) {
            auto spec = TaskWorkerSpecs(EThreadType::Async, EWorkerType::Fiber, workers);
            spec.fiber_count = fibers;
            spec.fiber_stack_size = stack_size;
            task_worker_specs_arr[static_cast<uint32>(type)] = spec;
        }

    };

};