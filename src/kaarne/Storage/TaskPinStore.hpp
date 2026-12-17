// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A principal's pinned tasks (kept per user on the server), the right rail's
// "Pinned tasks" list:
//   task_pin (principal_id FK principal ON DELETE CASCADE,
//             task_id FK task ON DELETE CASCADE,
//             pinned_at, PRIMARY KEY(principal_id, task_id))   -- schema v138.
//
// This store is the table's only writer. It knows nothing about visibility:
// the routes on top of it (GET / PUT / DELETE /api/me/pinned-tasks)
// check that the caller may see a task before pinning it, and leave out of
// the list a pinned task that has since become invisible (the pin stays).
//
// Every call joins the caller's transaction when one is open, else opens its
// own (BEGIN IMMEDIATE on SQLite), so the ceiling check and the insert of
// pin_task are one atomic step against any other writer of the same database.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // The most pins one principal may hold: the 201st is refused, so the one
    // list read stays bounded. A re-pin of a task already pinned is not a new
    // pin and is never refused by it.
    inline constexpr int kTaskPinLimit = 200;

    enum class TaskPinOutcome
    {
        Pinned,        // a new row; pinned_at is now (or the given stamp)
        AlreadyPinned, // the row was there; its FIRST pinned_at is kept and returned
        LimitReached,  // the principal already holds kTaskPinLimit pins: nothing written (409 pin_limit)
        UnknownTask,   // no task row with that id: nothing written (404)
    };

    struct TaskPinResult
    {
        TaskPinOutcome outcome = TaskPinOutcome::Pinned;
        std::string pinned_at; // set for Pinned and AlreadyPinned, empty otherwise
    };

    struct TaskPin
    {
        std::string task_id;
        std::string pinned_at;
    };

    // "YYYY-MM-DD HH:MM:SS.mmm", UTC: the stamp pin_task writes when none is
    // given. Milliseconds, so two pins made within one second still list in
    // the order they were made.
    [[nodiscard]] std::string task_pin_now_text();

    // Pins `task_id` for `principal_id`. Idempotent: pinning a pinned task
    // writes nothing and answers AlreadyPinned with the stored (first)
    // pinned_at. `pinned_at` empty = task_pin_now_text(); a caller (a test, an
    // import) may pass its own stamp. An unknown principal is refused by the
    // foreign key (an Error); an unknown task is the UnknownTask outcome.
    [[nodiscard]] std::expected<TaskPinResult, Error> pin_task(Database& db, std::int64_t principal_id, std::string_view task_id,
        std::string_view pinned_at = {});

    // Unpins `task_id` for `principal_id`. Idempotent: true when a row went,
    // false when it was not pinned (an unknown task or principal included).
    [[nodiscard]] std::expected<bool, Error> unpin_task(Database& db, std::int64_t principal_id, std::string_view task_id);

    // The principal's pins, newest pinned_at first (ties: task_id ascending,
    // so the order is the same on every backend). At most kTaskPinLimit rows
    // by the store's own rule; every row is returned, visible or not.
    [[nodiscard]] std::expected<std::vector<TaskPin>, Error> list_task_pins(Database& db, std::int64_t principal_id);
} // namespace kaarne::Storage
