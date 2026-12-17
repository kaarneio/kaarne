// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The reads behind GET /api/events
// moved unchanged out of Mcp/ApiRoutes.cpp:
// every statement here is character-for-character the one the event-stream
// tick, seed and update collector used to build and run themselves, with the
// same binds in the same order on the same connection. The watermark logic
// (cursors, paging decisions, scope and push rules) stays in ApiRoutes.cpp;
// these functions only run one statement each and hand each row to the
// caller's `on_row` AS IT IS STEPPED (so a step failure part-way through
// leaves exactly the earlier rows handled, as the inline callbacks did).
// Every row read is page-bounded by `page_rows` except the thread-state
// read, which (as before) reads every thread.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <string>

namespace kaarne::Storage
{
    // Whose stream a read runs for: the viewer's principal (inlined into the
    // participant EXISTS(...) as an integer, never a bind) and whether they
    // see every thread (then the participant test is the constant 1 / 'p').
    struct EventStreamViewer
    {
        std::int64_t principal_id = 0;
        bool sees_every_thread = false;
    };

    // The tables a watermark heads: "SELECT COALESCE(MAX(rowid), 0) FROM <t>"
    // (thread_messages = mailbox rows with a thread_id).
    enum class EventStreamTable
    {
        message_thread,
        thread_messages,
        agent_notification,
        question,
        channel_post,
        message_thread_participant,
    };
    [[nodiscard]] std::expected<std::int64_t, Error> event_stream_head_rowid(Database& db, EventStreamTable table);

    // "SELECT CAST(strftime('%s', 'now') AS INTEGER) - <lag_seconds>".
    [[nodiscard]] std::expected<std::int64_t, Error> event_stream_now_seconds_minus(Database& db, int lag_seconds);

    // Every thread with its workspace, state and whether the viewer may see it
    // (`visible` != 0).
    struct EventStreamThreadStateRow
    {
        std::string thread_id;
        std::int64_t workspace_id = 0;
        std::string state;
        std::int64_t visible = 0;
    };
    [[nodiscard]] std::expected<void, Error> event_stream_thread_state_rows(
        Database& db, const EventStreamViewer& viewer,
        const std::function<void(const EventStreamThreadStateRow&)>& on_row);

    // Updated rows with a timestamp second in (from, horizon], ORDER BY that
    // second, LIMIT page_rows: a dismissed notification, or a question
    // touched after birth (fingerprint = status|len(answer)|len(title)|len(body)).
    enum class EventStreamUpdateFamily
    {
        notification_dismissed,
        question_updated,
    };
    struct EventStreamUpdateRow
    {
        std::string id;
        std::int64_t workspace_id = 0;
        std::int64_t at_second = 0;
        std::string fingerprint;
    };
    [[nodiscard]] std::expected<void, Error> event_stream_update_rows(
        Database& db, EventStreamUpdateFamily family, std::int64_t from, std::int64_t horizon, int page_rows,
        const std::function<void(const EventStreamUpdateRow&)>& on_row);

    // Created rows of one family with rowid in (after, through], ORDER BY
    // rowid, LIMIT page_rows: (rowid, id, workspace_id, extra) where extra is
    // 'p'/'' (thread visible to the viewer), the notification kind, or the
    // question status.
    enum class EventStreamCreatedFamily
    {
        message_thread,
        agent_notification,
        question,
    };
    struct EventStreamCreatedRow
    {
        std::int64_t rowid = 0;
        std::string id;
        std::int64_t workspace_id = 0;
        std::string extra;
    };
    [[nodiscard]] std::expected<void, Error> event_stream_created_rows(
        Database& db, EventStreamCreatedFamily family, const EventStreamViewer& viewer, std::int64_t after, std::int64_t through,
        int page_rows,
        const std::function<void(const EventStreamCreatedRow&)>& on_row);

    // Thread messages (mailbox rows with a thread_id) with rowid > after,
    // ORDER BY rowid, LIMIT page_rows. thread_gone = the thread row is gone
    // (its workspace_id read NULL).
    struct EventStreamThreadMessageRow
    {
        std::int64_t rowid = 0;
        std::string thread_id;
        bool thread_gone = false;
        std::int64_t workspace_id = 0;
        std::int64_t thread_rowid = 0;
        std::int64_t is_first = 0; // the thread's first (origin) message
        std::int64_t visible = 0;  // the viewer takes part (or sees every thread)
    };
    [[nodiscard]] std::expected<void, Error> event_stream_thread_message_rows(
        Database& db, const EventStreamViewer& viewer, std::int64_t after, int page_rows,
        const std::function<void(const EventStreamThreadMessageRow&)>& on_row);

    // The viewer's own participant rows with rowid in (after, through], joined
    // to their thread, ORDER BY rowid, LIMIT page_rows.
    struct EventStreamParticipantRow
    {
        std::int64_t rowid = 0;
        std::string thread_id;
        std::int64_t workspace_id = 0;
        std::int64_t thread_rowid = 0;
        std::string added_by;
    };
    [[nodiscard]] std::expected<void, Error> event_stream_participant_rows(
        Database& db, std::int64_t after, std::int64_t through, std::int64_t principal_id, int page_rows,
        const std::function<void(const EventStreamParticipantRow&)>& on_row);

    // Channel posts with post_id in (after, through], ORDER BY post_id, LIMIT
    // page_rows; mentions_viewer != 0 when a 'principal' mention names the
    // viewer and the viewer is not the author.
    struct EventStreamChannelPostRow
    {
        std::int64_t post_id = 0;
        std::string channel_id;
        std::int64_t workspace_id = 0;
        std::int64_t mentions_viewer = 0;
    };
    [[nodiscard]] std::expected<void, Error> event_stream_channel_post_rows(
        Database& db, std::int64_t after, std::int64_t through, std::int64_t principal_id, int page_rows,
        const std::function<void(const EventStreamChannelPostRow&)>& on_row);
} // namespace kaarne::Storage
