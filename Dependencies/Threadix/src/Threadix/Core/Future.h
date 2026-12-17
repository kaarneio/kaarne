// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <Threadix/Core/enums/Types.h>
#include <Threadix/Core/Error.h>

#include <expected>
#include <future>
#include <memory>

namespace Threadix {
    /**
     * @brief A Future is a class that represents a value that will be available in the future.
     * @tparam T return type of the Future
     * @note This class is a wrapper around std::future
     * @note in order to use in lambda capture list use the as_ref() method and pass the Ref<Future<T>> to the lambda.
     * @important get() NEVER throws — a task exception (or an invalid/consumed future) comes
     *            back as TaskError inside the expected. Safe to call from exception-free
     *            consumers (Godot). Check `.has_value()`, read `*result` / `.error().message`.
     */
    template<class T>
    class Future {
        //---------------- Ctor,Dtor,Etc --------------->
    public:

        Future(std::future<T> future, ETaskType type) : m_future(std::move(future)) {};

        Future(Future &&other) noexcept { m_future = std::move(other.m_future); };

        Future(Future &) = delete;
        Future(const Future &) = delete;

        Future& operator=(Future& other) = delete;

        Future& operator=(Future&& other) noexcept {
            if (this != &other) {
                m_future = std::move(other.m_future);
            }
            return *this;
        };

        /**
         * @brief Returns the task's result, or the TaskError it failed with. Never throws.
         * @return std::expected<T, TaskError>
         */
        _NODISCARD std::expected<T, TaskError> get() noexcept {
            try { return m_future.get(); }
            catch (const CancelledTask&)    { return std::unexpected(TaskError{"task cancelled", true}); }
            catch (const std::exception& e) { return std::unexpected(TaskError{e.what()}); }
            catch (...)                     { return std::unexpected(TaskError{"unknown non-std exception"}); }
        };

        /**
         * @brief Returns whether the task finished after waiting for the specified time.
         * @return bool to indicate if the task is ready.
         */
        _NODISCARD _INLINE bool wait_for(const uint16 millis = 0)  { return m_future.wait_for(std::chrono::milliseconds(millis)) == std::future_status::ready; };

        /**
         * @brief Returns whether the task finished after waiting for the specified time in smaller nanoseconds
         * @return bool to indicate if the task is ready.
         */
        _NODISCARD _INLINE bool wait_for_precision(const uint64 nanos = 100) {
            return m_future.wait_for(std::chrono::nanoseconds(nanos)) == std::future_status::ready;
        };



        /**
         * @brief Returns a reference ptr to the Future.
         * @return Ref<Future<T>>
         * @note This is useful for passing the Future to a lambda capture list.
         */
        Ref<Future<T>> as_ref() { return make_ref<Future<T>>(std::move(*this)); };

    private:

        std::future<T> m_future;

    };

    // Specialization for void
    template<>
    class Future<void> {
    public:

        Future(std::future<void> future, ETaskType type) : m_future(std::move(future)) {};

        Future(Future &&other) noexcept { m_future = std::move(other.m_future); };

        Future(Future &) = delete;

        Future(const Future &) = delete;

        Future& operator=(Future&& other) noexcept {
            if (this != &other) {
                m_future = std::move(other.m_future);
            }
            return *this;
        };

        /**
         * @brief Returns a reference ptr to the Future.
         * @return Ref<Future<T>>
         * @note This is useful for passing the Future to a lambda capture list.
         */
        Ref<Future<void>> as_ref() { return make_ref<Future<void>>(std::move(*this)); };

        /**
         * @brief Waits for completion; returns the TaskError if the task failed. Never throws.
         * @return std::expected<void, TaskError>
         */
        _NODISCARD std::expected<void, TaskError> get() noexcept {
            try { m_future.get(); return {}; }
            catch (const CancelledTask&)    { return std::unexpected(TaskError{"task cancelled", true}); }
            catch (const std::exception& e) { return std::unexpected(TaskError{e.what()}); }
            catch (...)                     { return std::unexpected(TaskError{"unknown non-std exception"}); }
        };

        _NODISCARD _INLINE bool wait_for(const uint16 millis = 0)  { return m_future.wait_for(std::chrono::milliseconds(millis)) == std::future_status::ready; };

    private:

        std::future<void> m_future;
    };

}
