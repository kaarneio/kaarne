// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <Threadix/Core/Core.h>

namespace Threadix {

    /*!
     * @brief Point-in-time counters for one worker/lane — feed for a perf HUD or Tracy.
     * @note  Lifetime totals: tasks/sec = diff `completed` between two samples yourself.
     *        busy_nanos accumulates task execution time (assisted runs included), so
     *        utilization ≈ delta(busy_nanos) / (delta(wall) * thread_count).
     * */
    struct WorkerStats {

        uint64 enqueued = 0;     //tasks ever submitted to this worker
        uint64 completed = 0;    //tasks that finished (worker-run or work-assisted)
        uint64 pending = 0;      //enqueued - completed at sample time
        uint64 busy_nanos = 0;   //accumulated task execution time
        uint32 thread_count = 0; //OS threads serving this lane (0 = inline/fake lane)

    };

}
