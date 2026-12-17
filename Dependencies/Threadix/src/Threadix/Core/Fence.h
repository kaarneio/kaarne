// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <Threadix/Core/Core.h>

//------ Standard -------->
#include <atomic>

namespace Threadix {

    /*!
     * @brief GPU-style fence: a monotonic counter you signal PAST and wait ON — the
     *        "latch that counts up" this stub always wanted to be.
     * @usage Producer/consumer pipelines: the sim thread signal()s after finishing frame N,
     *        the render thread wait(N)s before consuming it. Values only ever go up, so a
     *        late waiter never blocks on an already-passed value.
     * @note  Built on C++20 atomic wait/notify. Passive primitive: behaves identically
     *        threaded or inline. Never throws.
     * */
    class Fence {
        //---------------- Ctor,Dtor,Etc --------------->
    public:

        Fence() = default;
        ~Fence() = default;

        Fence(const Fence&) = delete;
        Fence& operator=(const Fence&) = delete;

        //------------------ Logic --------------------->
    public:

        /*! @brief Advances the counter by one and wakes waiters. Returns the new value. */
        uint64 signal() noexcept {

            const auto value = m_value.fetch_add(1, std::memory_order_release) + 1;
            m_value.notify_all();
            return value;
        };

        /*! @brief Raises the counter to AT LEAST `target` (monotonic — never lowers it). */
        void signal_to(uint64 target) noexcept {

            auto current = m_value.load(std::memory_order_relaxed);
            while (current < target && !m_value.compare_exchange_weak(current, target, std::memory_order_release)) {}

            m_value.notify_all();
        };

        /*! @brief Blocks until the counter reaches `target`. Returns immediately if it already has. */
        void wait(uint64 target) const noexcept {

            auto current = m_value.load(std::memory_order_acquire);
            while (current < target) {
                m_value.wait(current, std::memory_order_acquire); //sleeps only while value == current
                current = m_value.load(std::memory_order_acquire);
            }
        };

        /*! @brief Non-blocking: has the counter reached `target`? */
        _NODISCARD bool try_wait(uint64 target) const noexcept { return m_value.load(std::memory_order_acquire) >= target; };

        _NODISCARD uint64 value() const noexcept { return m_value.load(std::memory_order_acquire); };

    private:

        std::atomic<uint64> m_value = 0;

    };

}
