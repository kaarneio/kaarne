// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Storage for a two-way, replyable
// thread between an agent session and the human(s) who can see its
// workspace, replacing the one-way session(action="notify")/agent_notification
// model for this new `message` verb. Short version:
//
//   - Thread-level state (open/resolved, which session/task started it) has
//     no honest per-message home, so it gets its own small table,
//     `message_thread`.
//   - Each individual message (the agent's first message, every reply
//     either side sends) is a ROW IN THE EXISTING `mailbox` table
//     (Mailbox.hpp) -- reusing the physical table,
//     NOT reusing its claim/visibility semantics
//     (mailbox_send/mailbox_receive/mailbox_extend/mailbox_delete): a
//     thread message must stay visible forever until a human explicitly
//     resolves the thread, the opposite contract from a single-consumer
//     work queue. This file writes/reads those rows directly instead,
//     scoped to queue = "thread:" + thread_id (its own namespace, so
//     FollowUpQueue's per-session queues and "broadcast:<workspace>" never
//     see them) and thread_id IS NOT NULL.
//
// `direction` is 'agent_to_user' (the agent's own message(to="user", ...)
// call) or 'user_to_agent' (a human's reply, POST /api/agent-sessions/
// :id/messages's own `thread` field, ApiRoutes.cpp) -- plain TEXT, no CHECK
// constraint enforced in SQL (same "ALTER-adding a CHECK against a live,
// non-empty STRICT table is needless migration risk" reasoning kSchemaDdl's
// own comment on these columns gives), validated by kDirection* below
// instead. `read_at` is only ever set on an agent_to_user THREAD row (the
// "inbound:" rows at the bottom of this file reuse it
// as their acknowledgement stamp, in their own queue namespace) (a
// thread with unread USER-FACING messages -- i.e. messages the
// human hasn't read -- persists past its origin session's own end); mailbox's
// existing `priority` column IS this message's priority field, no new
// column needed.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    // The only two legal `direction` values -- exported so ApiRoutes.cpp
    // and this file's own tests never hand-spell the strings twice.
    inline constexpr std::string_view kMessageDirectionAgentToUser = "agent_to_user";
    inline constexpr std::string_view kMessageDirectionUserToAgent = "user_to_agent";

    struct MessageThreadRow
    {
        std::string thread_id;
        std::int64_t workspace_id = 0;
        // Empty = NULL: the sender's session row was deleted (v86, ON
        // DELETE SET NULL -- threads outlive their sender).
        std::string origin_session_id;
        std::string origin_task_id; // empty = none
        std::string state;          // "open" | "resolved"
        std::string created_at;
        std::string last_activity_at;
        // The sender session's role/title as recorded
        // when it last posted an agent_to_user message here. Empty = none
        // recorded (ad hoc / untitled, or a pre-v86 thread whose session
        // was already gone at migration time). Read only as the fallback
        // for a deleted sender; resolve_thread_senders prefers the live row.
        std::string sender_role;
        std::string sender_title;
    };

    // GET /api/inbox's own row shape: a MessageThreadRow plus the two
    // fields that route actually needs to render a list item without a
    // second round trip per thread -- unread_count (the "unread
    // user-facing messages" test, and the v1 badge) and a
    // preview of the most recent message either side sent.
    struct MessageThreadSummary
    {
        MessageThreadRow thread;
        std::int64_t unread_count = 0;   // agent_to_user rows with read_at IS NULL, or unread for the viewer
        std::string last_message_text;   // empty = thread has no messages (should not happen in practice)
        std::string last_message_direction;
        std::string last_message_created_at;
    };

    struct CreatedThread
    {
        std::string thread_id;
        std::string message_id;
    };

    // Creates a NEW thread plus its origin agent_to_user message, atomically
    // (and records the origin session's current role/title
    // on the thread as its sender_role/sender_title snapshot)
    // (one Transaction -- a thread that exists with zero messages, or a
    // message with a dangling thread_id, are both states nothing downstream
    // expects). Refuses (Error) an unknown `origin_session_id` -- same "no
    // dangling reference at write time" discipline create_notification's own
    // session_id check already uses -- or an empty `text`. `origin_task_id`
    // empty means "no task behind this" (a thread with no task provenance is
    // a normal, honest state, same as agent_session.role's own NULL
    // convention). `priority` is stored on the mailbox row
    // (its own `priority` column) verbatim, not interpreted here.
    [[nodiscard]] std::expected<CreatedThread, Error> create_message_thread(
        Database& db, std::int64_t workspace_id, std::string_view origin_session_id, std::string_view origin_task_id,
        std::string_view text, int priority = 0);

    // A thread the DAEMON opens to tell the user something. It has
    // no session behind it: origin NULL, the sender snapshot reads role "daemon"
    // (kThreadSenderDaemon), and nobody receives a reply (the reply route refuses
    // one and says so). The id is derived from `once_key`, so the primary key is
    // the once-rule across connections, and a resolved thread still counts. Nullopt
    // = already told. Joins the caller's open transaction (the caller seeds the
    // participants in it, seed_thread_participants), else opens its own.
    inline constexpr std::string_view kThreadSenderDaemon = "daemon";
    [[nodiscard]] std::expected<std::optional<CreatedThread>, Error> create_daemon_thread_once(
        Database& db, std::int64_t workspace_id, std::string_view once_key, std::string_view sender_title, std::string_view text);

    // Appends a reply into an EXISTING thread and bumps its
    // last_activity_at. An agent_to_user post (only ever the thread's own
    // origin session -- ToolsMemory's write_user_message enforces that)
    // also refreshes the sender_role/sender_title snapshot from that
    // session's row, while the row exists. nullopt (not Error) for an unknown thread_id -- the
    // route decides what HTTP status that is, same "absence is a normal
    // answer" convention find_workspace_id/find_repo_id already use.
    // `direction` must be one of the two kMessageDirection* constants above
    // -- an Error (caller mistake, not a runtime "not found") for anything
    // else. Deliberately does NOT touch `state`: a reply into a resolved
    // thread stays resolved until a human explicitly PATCHes it back open
    // (ApiRoutes.cpp's PATCH /api/inbox/:thread) -- no implicit reopen.
    //
    // `author` records WHO wrote a
    // reply -- mailbox.author_principal_id, and author_device_id when the
    // reply came from a paired phone (NULL from a desktop/principal token).
    // The /api reply route passes it for every user_to_agent row; omitted
    // (an agent_to_user post, an older caller) both columns stay NULL.
    struct MessageAuthor
    {
        std::int64_t principal_id{};
        std::optional<std::string> device_id;
    };
    [[nodiscard]] std::expected<std::optional<std::string>, Error> post_thread_message(
        Database& db, std::string_view thread_id, std::string_view direction, std::string_view text, int priority = 0,
        const std::optional<MessageAuthor>& author = std::nullopt);

    // A thread a
    // HUMAN starts by addressing an agent. Same birth as create_message_thread
    // (thread row + its first message, atomically; origin = `origin_session_id`,
    // the agent the human wrote to, so session_continues_thread lets that
    // agent's message(to="user", thread=...) answer in it; sender_role/title
    // snapshot from its row; no origin task), except the first row is
    // user_to_agent and records `author`. Joins the caller's open transaction
    // when there is one (create_user_thread's single unit), else opens its own.
    // Same refusals: an unknown session or empty text is an Error.
    [[nodiscard]] std::expected<CreatedThread, Error> create_message_thread_from_user(
        Database& db, std::int64_t workspace_id, std::string_view origin_session_id, std::string_view text, const MessageAuthor& author);

    // Removes `thread_id` and every row of it (its mailbox
    // rows, participants, read watermarks) in one transaction. Used ONLY to
    // undo a user-born thread whose first message could not be delivered (the
    // agent's process ended between the route's liveness check and the write),
    // so the Inbox never shows a message the agent never got. false = no such
    // thread (nothing removed).
    [[nodiscard]] std::expected<bool, Error> discard_message_thread(Database& db, std::string_view thread_id);

    // True when `thread_id`'s FIRST message (lowest mailbox
    // rowid) is user_to_agent -- a thread a human started
    // (create_message_thread_from_user). false for an agent-started thread,
    // or an unknown / empty thread.
    [[nodiscard]] std::expected<bool, Error> thread_started_by_user(Database& db, std::string_view thread_id);

    // Marks every currently-unread message of `direction` in `thread_id` as
    // read (read_at = now). Returns the count actually marked (0 is a
    // normal, harmless answer -- "already all read" or "no such thread" are
    // indistinguishable here on purpose, same as an UPDATE affecting zero
    // rows anywhere else in this codebase; a caller that needs to
    // distinguish "no such thread" should find_message_thread first). No
    // HTTP route calls this yet (the routes so far are
    // create-via-reply, list, and resolve) -- exposed now because GET
    // /api/inbox's own unread_count needs read_at to be settable somewhere
    // to be testable at all, and the Dashboard Inbox will wire an actual
    // "mark read" route straight onto this same primitive rather than
    // inventing a second one.
    //
    // The "persist until read or resolved" half: after marking agent_to_user rows read, the thread is
    // also resolved -- in the same call, idempotently -- when it now has
    // no unread agent_to_user row left AND its origin session has already
    // ended (agent_session.status is no longer 'running', or -- v86 --
    // the session row was deleted, origin NULL). That is the
    // thread auto_close_threads_for_ended_session() below deliberately
    // skipped at session end because the user had not read it yet. The
    // mark-read route inherits this by calling this same primitive. A
    // failure of that follow-up UPDATE is returned as an Error; retrying
    // the whole call is safe (the mark is a no-op the second time, the
    // resolve is conditional).
    //
    // Workspace-wide
    // threads + per-member read state (schema v100 message_thread_read).
    // `reader_principal_id` names WHO read. nullopt = the legacy call
    // (above, unchanged: returns rows whose read_at it set). Set: the
    // reader's own watermark (message_thread_read.read_through) moves
    // forward to the newest agent_to_user `created` in the thread (never
    // backwards; no row is written for a thread with no agent_to_user
    // message), then the legacy read_at UPDATE and the unchanged resolve
    // step run, all in ONE transaction (joining the caller's own when one is
    // open, same sqlite3_get_autocommit probe update_agent_session uses).
    // The return value is then the agent_to_user rows newly read FOR THIS
    // READER (created > its previous watermark): another member having read
    // them first does not make them read for this one, and a re-mark is 0.
    // A reader with a direction other than agent_to_user is an Error
    // (watermarks only exist for user-facing messages).
    //
    // The auto-resolve rule is deliberately NOT per member: a thread
    // resolves when it has been read BY ANYONE (no agent_to_user row with
    // read_at IS NULL -- mailbox.read_at stays the workspace-wide "first
    // read by anyone" marker) AND its origin LINEAGE has ended. "Read by
    // every member" could never fire for a member who never opens the
    // Inbox.
    [[nodiscard]] std::expected<std::int64_t, Error> mark_thread_messages_read(
        Database& db, std::string_view thread_id, std::string_view direction,
        std::optional<std::int64_t> reader_principal_id = std::nullopt);

    // `principal_id`'s read watermark on `thread_id` -- the
    // newest agent_to_user mailbox.created that principal has read (same
    // '%Y-%m-%dT%H:%M:%fZ' text as mailbox.created, so a message is read
    // for them iff created <= this). nullopt = no row: they have read
    // nothing in this thread (or the thread does not exist). For GET
    // /api/inbox/:thread/messages's per-caller readAt.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> thread_read_through(
        Database& db, std::string_view thread_id, std::int64_t principal_id);

    // A
    // thread auto-closes when its origin session ends, EXCEPT a thread
    // with unread user-facing (agent_to_user, read_at IS NULL) messages,
    // which persists until read (mark_thread_messages_read above closes it
    // then) or resolved by hand. "read" here is still
    // read_at, i.e. read BY ANYONE -- per-member watermarks
    // (message_thread_read) never hold a thread open. Resolves every OPEN thread whose
    // origin_session_id is `session_id` and that has no such unread row;
    // returns how many it resolved. Called by Storage::update_agent_session
    // (AgentSessionStore.cpp) inside the same transaction as the status
    // transition to exited/killed -- the one choke point every session-end
    // path goes through. Pure SQL, no knowledge of the caller's transaction
    // state (the caller owns atomicity).
    //
    // The lineage owns its threads, so
    // a session that has a rotation SUCCESSOR (some row names it as
    // rotated_from_session_id) closes NOTHING -- its threads continue under
    // the successor. The LINEAGE HEAD's end closes every open thread of the
    // whole lineage (any iteration's origin) with nothing unread.
    [[nodiscard]] std::expected<std::int64_t, Error> auto_close_threads_for_ended_session(
        Database& db, std::string_view session_id);

    // The session-row badge's data:
    // per origin session, how many agent_to_user messages across ALL of
    // its threads the human has not read yet (read_at IS NULL), counted
    // regardless of thread state -- the same definition GET /api/inbox's
    // own per-thread unreadCount uses, so the two surfaces never disagree.
    // Query-time COUNT, one IN (...) batch for the whole set (the
    // board-row builder's own batching discipline), served by
    // mailbox_thread_idx + message_thread_origin_session_idx -- no
    // maintained counter column to keep in sync. A session with zero
    // unread is simply absent from the map. Empty input short-circuits
    // without touching the database.
    [[nodiscard]] std::expected<std::unordered_map<std::string, std::int64_t>, Error> unread_message_counts_for_sessions(
        Database& db, const std::vector<std::string>& session_ids);

    // nullopt for an unknown thread_id.
    [[nodiscard]] std::expected<std::optional<MessageThreadRow>, Error> find_message_thread(
        Database& db, std::string_view thread_id);

    // The LINEAGE owns a thread, not the one iteration that opened it. No
    // schema change: message_thread.origin_session_id keeps naming the
    // iteration that wrote the thread (an exited predecessor, usually), and
    // these helpers read the v89 agent_session lineage columns to answer
    // "same conversation".
    //
    // true when `session_id` may continue (append to / reply into) `thread`:
    // it IS the thread's origin session, or both rows exist and carry the
    // same non-NULL lineage_id. A thread whose origin is NULL (its whole
    // lineage was deleted) is continued by nobody. A foreign session -- a
    // different lineage -- is false.
    [[nodiscard]] std::expected<bool, Error> session_continues_thread(
        Database& db, const MessageThreadRow& thread, std::string_view session_id);

    // The lineage HEAD of `session_id`'s lineage: the member no other session
    // names as rotated_from_session_id (the session itself when it never
    // rotated). nullopt when `session_id` has no agent_session row. A reply
    // to a thread whose owner iteration has rotated is routed to this id.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> find_lineage_head_session(
        Database& db, std::string_view session_id);

    // The OPEN threads belonging to `session_id`'s whole lineage (the session
    // itself when it never rotated), newest activity first, at most `limit`.
    // The successor brief lists these so the new iteration knows where to
    // report.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_open_thread_ids_for_lineage(
        Database& db, std::string_view session_id, int limit);

    // GET /api/inbox's own list: every thread across `workspace_ids`
    // (nullopt = every workspace, an admin's own view -- same convention
    // list_active_notifications_for_workspaces already uses; an empty
    // vector short-circuits without touching the database, same reasoning),
    // open threads before resolved, newest last_activity_at first within
    // each group. Capped at `limit`.
    //
    // `viewer_principal_id` set = each unread_count is FOR
    // THAT PRINCIPAL -- agent_to_user rows with created > COALESCE(its
    // message_thread_read.read_through, ''), batched in one query as before.
    // Which threads are listed does not depend on it (visibility stays the
    // workspace set). nullopt = the legacy shared count (read_at IS NULL).
    [[nodiscard]] std::expected<std::vector<MessageThreadSummary>, Error> list_threads_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, int limit = 50,
        std::optional<std::int64_t> viewer_principal_id = std::nullopt);

    // Who sent a thread, resolved
    // at READ time from agent_session/work_link/plan/task/question (no
    // denormalised copy on message_thread or mailbox). One hop of the
    // sender's delegation chain: the session that launched the previous
    // hop (spawned_by work_link).
    struct ThreadSenderHop
    {
        std::string session_id;
        std::string role;  // empty = ad hoc, or the hop's row is gone
        std::string title; // empty = none, or the hop's row is gone
    };

    struct ThreadSenderIdentity
    {
        // false when the origin session's agent_session row no longer
        // exists (a deleted sender: origin_session_id is NULL since v86, or
        // an orphan). role/title then come from the thread's own recorded
        // sender_role/sender_title snapshot (empty when none
        // was recorded), status is empty, and origin resolves from what
        // the thread itself records (origin_task_id). A daemon thread (no session
        // ever, kThreadSenderDaemon) reads true: nothing was deleted.
        bool session_found = false;
        std::string role;   // agent_session.role, empty = ad hoc
        std::string title;  // agent_session.title, empty = none
        std::string status; // running | exited | killed
        // Where the work came from: the thread's own origin_task_id when it
        // has one (the task the agent was on when it wrote), else the
        // session's own 'spawned' work_link (plan/task/question). Empty
        // origin_kind = none known. origin_title is empty when the work
        // item itself no longer exists.
        std::string origin_kind;
        std::string origin_id;
        std::string origin_title;
        std::string origin_plan_id; // the task/question's own plan, empty = loose or a plan origin
        // Nearest parent first, up to the root. Empty for a root session.
        std::vector<ThreadSenderHop> parent_chain;
        // One correspondent per
        // lineage. When the origin session belongs to a rotation lineage,
        // role/title/status above are the lineage HEAD's (the live
        // correspondent, not the exited iteration that happened to write
        // the thread), and these name it. All empty/0 for a session that
        // never rotated. `iteration` is the head's rotation_iteration.
        std::string lineage_id;
        std::string head_session_id;
        std::int64_t iteration = 0;
    };

    // Batched over every thread passed in (a handful of IN (...) reads for
    // the whole list, never one query per row). Keyed by thread_id; every
    // input thread gets an entry, found or not. Read-only, plain db() read.
    [[nodiscard]] std::expected<std::unordered_map<std::string, ThreadSenderIdentity>, Error> resolve_thread_senders(
        Database& db, const std::vector<MessageThreadRow>& threads);

    // PATCH /api/inbox/:thread's own write. `state` must be "open" or
    // "resolved" -- an Error (caller mistake) for anything else, checked
    // BEFORE the existence lookup so a malformed request always reads the
    // same regardless of whether the id happens to exist. false (not an
    // Error) for an unknown thread_id, or one that belongs to a different
    // workspace than `workspace_id` names -- same "not found" convention
    // dismiss_notification's own (notification_id, workspace_id) pair uses.
    [[nodiscard]] std::expected<bool, Error> set_thread_state(
        Database& db, std::string_view thread_id, std::int64_t workspace_id, std::string_view state);

    // ------------------------------------------------------------------
    // "Inbound" rows (the guard): which messages a session was
    // handed INSIDE a wait result (orchestrator wait / build wait,
    // reason="message") and has not acknowledged yet.
    //
    // Same physical `mailbox` table and v81 columns as the thread rows
    // above -- no schema change -- in their own queue namespace,
    // "inbound:" + session_id (FollowUpQueue's queues are the bare session
    // id, threads are "thread:<id>", so neither ever sees these):
    //   direction = 'user_to_agent' (an inbound message),
    //   thread_id = NULL            (so no thread/inbox/unread-badge query,
    //                                all keyed on thread_id, counts them),
    //   body      = JSON {text, from, threadId?, attachments[]},
    //   read_at   = NULL until ACKNOWLEDGED (report / work update / a
    //               reply to the sender / orchestrator ack),
    //   received  = how many times a later wait RE-delivered it (mailbox's
    //               own documented redelivery counter).
    // Why these rows exist at all rather than reusing the delivered
    // message's own row: a wait-window delivery never has one (queue_
    // message's wait branch bypasses FollowUpQueue entirely, and a
    // FollowUpQueue row is deleted on delivery anyway), and only thread
    // replies have a durable row whose read_at already means something
    // else ("the human read it"). Why the DB rather than registry
    // memory: every agent's wait/report/work update runs in its own nested
    // kaarne.exe over this same database, so a row is visible to all of
    // them with no extra proxy route.
    // ------------------------------------------------------------------

    // A wait re-delivers an unacknowledged message at most this many times
    // before it blocks normally again -- and from then on the session is
    // flagged "message not acted on" (UnackedInboundSummary::flagged).
    inline constexpr std::int64_t kInboundMaxRedeliveries = 3;

    struct InboundAttachment
    {
        std::string name;
        std::int64_t bytes = 0;
        std::string kind;
        std::string path; // The saved file (empty for an older row)
    };

    struct InboundMessage
    {
        std::string id;        // mailbox row id (empty on a record_inbound_messages input)
        std::string text;
        std::string from;      // "user" | a sender session id | "operator"
        std::string thread_id; // message_thread id when a thread reply; "" otherwise
        std::vector<InboundAttachment> attachments;
        std::string question_id; // The question a ruling message is about; "" otherwise (body JSON key, no column)
        // A channel @mention wake -- the channel and the
        // post ("" / 0 otherwise); body JSON keys channelId/postId, no column.
        std::string channel_id;
        std::int64_t post_id = 0;
        std::int64_t redeliveries = 0; // mailbox.received
        std::string created_at;
    };

    // One row per message, in order. Messages with an empty `from` are
    // skipped (a system notification -- e.g. a build job's started/
    // finished line -- is never an instruction to acknowledge); returns how
    // many rows were written.
    [[nodiscard]] std::expected<std::int64_t, Error> record_inbound_messages(
        Database& db, std::string_view session_id, const std::vector<InboundMessage>& messages);

    // `from_session`'s unacknowledged rows become `to_session`'s
    // (a sleeper's successor answers its mail). Returns how many moved.
    [[nodiscard]] std::expected<std::int64_t, Error> move_unacked_inbound(
        Database& db, std::string_view from_session, std::string_view to_session);

    // Every unacknowledged row for `session_id`, oldest first.
    [[nodiscard]] std::expected<std::vector<InboundMessage>, Error> list_unacked_inbound(Database& db, std::string_view session_id);

    // The redelivery step, ONE atomic statement: every unacknowledged row
    // with fewer than `max_redeliveries` redeliveries gets +1 and is
    // returned (post-increment counts), oldest first. Empty = nothing left
    // to re-deliver (no unacked row, or all of them exhausted).
    [[nodiscard]] std::expected<std::vector<InboundMessage>, Error> redeliver_unacked_inbound(
        Database& db, std::string_view session_id, std::int64_t max_redeliveries = kInboundMaxRedeliveries);

    // Acknowledges (read_at = now) `session_id`'s unacked rows -- all of
    // them, or only those whose `from` equals `from_filter` (a reply sent
    // to that one author). Returns how many were acknowledged; 0 is the
    // ordinary "nothing pending" answer.
    [[nodiscard]] std::expected<std::int64_t, Error> ack_inbound_messages(
        Database& db, std::string_view session_id, std::optional<std::string_view> from_filter = std::nullopt);

    // The same per-author ack for a sender known by more than one spelling (the daemon's
    // rows already stored under its earlier name and the "kaarne-daemon" rows it writes now): acknowledges the unacked
    // rows whose `from` equals ANY of `authors`. Rows from other senders stay unread. An empty list acknowledges nothing.
    [[nodiscard]] std::expected<std::int64_t, Error> ack_inbound_messages_from_any(
        Database& db, std::string_view session_id, const std::vector<std::string_view>& authors);

    // Acknowledges `session_id`'s unacked rows that are exactly
    // this message (text, sender and thread), because it is being delivered
    // again as a fresh message. Returns how many were acknowledged.
    [[nodiscard]] std::expected<std::int64_t, Error> ack_inbound_matching(
        Database& db, std::string_view session_id, std::string_view text, std::string_view from, std::string_view thread_id);

    // Acknowledges `session_id`'s
    // unacked channel-mention rows of ONE channel -- every one of them
    // (`through_post_id` unset: the session posted to that channel), or only
    // those whose post is at or before `through_post_id` (the session's read
    // cursor moved past them). Rows of other channels and non-channel rows
    // are never touched. Returns how many were acknowledged.
    [[nodiscard]] std::expected<std::int64_t, Error> ack_inbound_channel_messages(
        Database& db, std::string_view session_id, std::string_view channel_id,
        std::optional<std::int64_t> through_post_id = std::nullopt);

    // The board-row data (AgentSessionJson.cpp), one GROUP BY over the
    // whole listed set: unacked count, and whether any of them has already
    // been re-delivered kInboundMaxRedeliveries times (the "message not
    // acted on" flag). A session with nothing unacked is absent.
    struct UnackedInboundSummary
    {
        std::int64_t count = 0;
        std::int64_t max_redeliveries = 0;
        bool flagged = false;
    };
    [[nodiscard]] std::expected<std::unordered_map<std::string, UnackedInboundSummary>, Error> unacked_inbound_summaries_for_sessions(
        Database& db, const std::vector<std::string>& session_ids);

    // Moved from Mcp/ApiRoutes.cpp
    // (GET /api/inbox/:thread/messages): every mailbox row of `thread_id`,
    // oldest first (created, then insertion order) -- id, body, direction,
    // priority, created, read_at, author_principal_id, author_device_id --
    // prepared and bound; the route steps it after its other reads, exactly
    // as it stepped its inline statement.
    [[nodiscard]] std::expected<Statement, Error> prepare_thread_messages_query(Database& db, std::string_view thread_id);
} // namespace kaarne::Storage
