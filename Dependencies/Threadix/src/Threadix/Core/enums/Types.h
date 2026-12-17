// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
//Determine on your own how many tasks types you might need.

#include "Threadix/Core/Core.h"

#include <functional>

namespace Threadix {

    /* Canonical queued-task type. move_only_function (C++23) accepts everything
       std::function did PLUS move-only captures (unique_ptr, packaged_task, futures) —
       no shared_ptr wrapper dance needed to make callables copyable. */
    using Task = std::move_only_function<void()>;

    enum class ETaskType : uint8 {
        Main,
        T1,
        T2,
        T3,
        T4,
        T5,
        T6,
        T7,
        T8,
        T9,
        T10,
        T11,
        T12,
        T13,
        T14,
        T15,
        T16,
        T17,
        T18,
        T19,
        T20,
        T21,
        T22,
        T23,
        T24,
        T25,
        T26,
        T27,
        T28,
        T29,
        T30,
        T31,
    };

    //TODO implement usage.
    enum class ETaskAffinity {
        Low,
        Medium,
        High
    };

    enum class EThreadType : uint8 {
        Async,
        NonAsync //TODO think of a better name like Synchronous Aka not Async..
    };

    enum class EWorkerType : uint8 {
        Thread,
        Threadpool,
        Fiber //fiber-scheduled job lane: waits inside jobs yield the fiber instead of blocking the thread
        //Custom //TODO not used atm. -> Use to set your own threading func to a worker.
    };

    /* Count of enum entries (Main..T31 inclusive) — arrays indexed by ETaskType need T31+1 slots. */
    constexpr sizet c_max_task_types = (sizet) ETaskType::T31 + 1;

}