// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <Threadix/Core/Core.h>

//------ Standard -------->
#include <atomic>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>

namespace Threadix {

    /*!
     * @brief What a failed task threw, as a value.
     * @important Exceptions NEVER propagate past the Threadix boundary — consumers built
     *            without exception support (Godot) would hard-crash on an escaping throw.
     *            Failures surface either through Future::get() (std::expected) or through
     *            the Errors handler below for fire-and-forget tasks.
     * */
    struct TaskError {
        std::string message;
        bool cancelled = false; //true when the task was skipped/aborted via CancelSource — not a failure
    };

    /*! @brief Internal control-flow marker thrown by the cancelable wrappers when a task's
     *         stop_token is already triggered — surfaces as TaskError{cancelled=true} from
     *         Future::get() and is deliberately NOT reported through Errors. */
    struct CancelledTask {};

    namespace Errors {

        using Handler = std::function<void(const TaskError&)>;

        namespace Detail {
            inline std::mutex g_handler_mutex;
            inline Handler g_handler;                       //empty -> default stderr log
            inline std::atomic<uint64> g_error_count = 0;
        }

        /*! @brief Install the sink for task errors (latched/barrier/raw-enqueued tasks).
         *  @warning Runs on WHATEVER thread the task failed on — keep it thread-safe and
         *           cheap (a log line / Godot push_error, not gameplay logic). Pass an
         *           empty Handler to restore the default stderr log. */
        _INLINE void set_handler(Handler handler) {
            std::lock_guard lock(Detail::g_handler_mutex);
            Detail::g_handler = std::move(handler);
        }

        _NODISCARD _INLINE uint64 error_count() { return Detail::g_error_count.load(std::memory_order_relaxed); }
        _INLINE void reset_error_count()        { Detail::g_error_count.store(0, std::memory_order_relaxed); }

        _INLINE void report(const TaskError& error) noexcept {

            Detail::g_error_count.fetch_add(1, std::memory_order_relaxed);

            Handler handler;
            {
                std::lock_guard lock(Detail::g_handler_mutex);
                handler = Detail::g_handler;
            }

            //A throwing handler must not take the process down either.
            try {
                if (handler)
                    handler(error);
                else
                    std::fprintf(stderr, "[Threadix] task error: %s\n", error.message.c_str());
            }
            catch (...) {
                std::fprintf(stderr, "[Threadix] error handler itself threw (original error: %s)\n", error.message.c_str());
            }
        }
    }

    /*!
     * @brief Runs a callable, converting any escaping exception into Errors::report().
     *        The exception STOPS here: workers survive, latches/barriers still release.
     * */
    template<class F>
    void run_guarded(F&& task) noexcept {
        try { std::forward<F>(task)(); }
        catch (const CancelledTask&)    { /* cooperative skip — not an error */ }
        catch (const std::exception& e) { Errors::report({e.what()}); }
        catch (...)                     { Errors::report({"unknown non-std exception"}); }
    }

}
