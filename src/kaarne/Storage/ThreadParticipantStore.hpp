// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/ChannelStore.hpp" // ChannelAttachmentInput
#include "kaarne/Storage/MessageThreadStore.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The message_thread_participant
// table's primitives: which humans take part in an Inbox thread, and how each
// got there (origin / reply / mention / backfill). Threads themselves stay in
// MessageThreadStore; this store only reads message_thread to scope by
// workspace.
//
// Mechanism, not policy: who is added when (initial participants, replies,
// @mention invites) and whether an admin sees every thread regardless
// are the callers' job.
namespace kaarne::Storage
{
    enum class ThreadParticipantAddedBy
    {
        Origin,   // an initial participant, when the agent opened the thread
        Reply,    // replied in the thread
        Mention,  // invited by an @mention (added_by_principal_id = who mentioned)
        Backfill, // the v102 migration
    };

    [[nodiscard]] std::string_view thread_participant_added_by_text(ThreadParticipantAddedBy added_by);

    // Adds `principal_id` to `thread_id`. Idempotent: true = added now; false
    // = already a participant, and the existing row (its added_by, added_at)
    // is kept. An unknown thread or principal is an Error (FK), nothing
    // written. added_at = now ('%Y-%m-%dT%H:%M:%fZ', mailbox.created's
    // format).
    [[nodiscard]] std::expected<bool, Error> add_thread_participant(
        Database& db, std::string_view thread_id, std::int64_t principal_id, ThreadParticipantAddedBy added_by,
        std::optional<std::int64_t> added_by_principal_id = std::nullopt);

    struct ThreadParticipantRecord
    {
        std::int64_t principal_id{};
        std::string slug; // the principal's slug
        ThreadParticipantAddedBy added_by{};
        std::optional<std::int64_t> added_by_principal_id; // nullopt = none, or that principal was deleted
        std::string added_at;
    };

    // The thread's participants in the order they were added (added_at, then
    // principal_id). Empty for an unknown thread.
    [[nodiscard]] std::expected<std::vector<ThreadParticipantRecord>, Error> list_thread_participants(
        Database& db, std::string_view thread_id);

    [[nodiscard]] std::expected<bool, Error> is_thread_participant(Database& db, std::string_view thread_id, std::int64_t principal_id);

    // The threads `principal_id` takes part in, limited to the given
    // workspaces (nullopt = every workspace; an empty set = none), newest
    // activity first (message_thread.last_activity_at DESC, then thread_id).
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_thread_ids_for_participant(
        Database& db, std::int64_t principal_id, const std::optional<std::vector<std::int64_t>>& workspace_ids);

    // read helpers for the participant-scoped Inbox. Nothing below writes a
    // thread row or a participant row.

    // THE thread-scope predicate: an instance admin
    // (principal.is_admin) sees every thread regardless of participation;
    // everyone else sees only the threads they take part in. The unified
    // Inbox list (ChannelStore list_inbox_items), the per-thread gates
    // (via thread_visible_to) and the event scoping all decide through
    // this one function, so a different rule is a one-line change here.
    [[nodiscard]] constexpr bool thread_scope_bypassed(bool viewer_is_admin) noexcept
    {
        return viewer_is_admin;
    }

    // Whose Inbox is being read, resolved once. workspace_ids: an admin's is
    // nullopt (every workspace, as GET /api/inbox's admin view always was);
    // anyone else's is their workspace_member rows (memberships only, never
    // the workspace_link expansion -- the rule GET /api/inbox uses).
    struct InboxViewerScope
    {
        std::int64_t principal_id{};
        bool is_admin{};
        bool sees_every_thread{}; // thread_scope_bypassed(is_admin)
        std::optional<std::vector<std::int64_t>> workspace_ids;
    };

    // nullopt (not an error) for an unknown or revoked principal.
    [[nodiscard]] std::expected<std::optional<InboxViewerScope>, Error> inbox_viewer_scope(Database& db, std::int64_t principal_id);

    // Upper bound on how many thread summaries list_visible_thread_summaries
    // reads from list_threads_for_workspaces to find a non-admin viewer's
    // threads (that function applies its LIMIT before this filter can run).
    inline constexpr int kVisibleThreadScanMax = 2000;

    // The thread summaries `viewer` may see, in list_threads_for_workspaces'
    // order (open first, newest activity first), at most `limit`, each with
    // the viewer's own unread_count -- the rows GET /api/inbox's `threads`
    // array is built from, unchanged in shape, only the set filtered:
    // sees_every_thread -> every thread of the viewer's workspaces; otherwise
    // only the threads the viewer is a participant of. A projection of
    // MessageThreadStore's public list, never a copy. Because that list caps
    // before this filter runs, a non-admin's scan starts at `limit` and grows
    // x4 (up to kVisibleThreadScanMax rows) until every wanted participant
    // thread is found or the workspaces run out of threads; a participant
    // thread ranked beyond kVisibleThreadScanMax threads of its workspaces is
    // not listed (it stays reachable by id).
    [[nodiscard]] std::expected<std::vector<MessageThreadSummary>, Error> list_visible_thread_summaries(
        Database& db, const InboxViewerScope& viewer, int limit = 50);

    // The per-thread gate (GET /api/inbox/:thread/messages, read, PATCH):
    // false for an unknown thread or an unknown/revoked principal; true for a
    // principal passing thread_scope_bypassed; otherwise true only for a
    // participant who is still a member of the thread's workspace.
    [[nodiscard]] std::expected<bool, Error> thread_visible_to(Database& db, std::string_view thread_id, std::int64_t principal_id);

    // The gate every per-thread Inbox route applies (GET .../messages, read,
    // PATCH, GET .../participants and the thread reply of POST
    // /api/agent-sessions/:id/messages -- all through ApiRoutes.cpp's
    // thread_route_gate_passes, which only forwards here): an admin passes
    // (thread_scope_bypassed); anyone else must see the thread's workspace
    // (workspace_visible_to) AND take part in the thread (thread_visible_to).
    // false reads as "no such thread" to the caller.
    [[nodiscard]] std::expected<bool, Error> thread_gate_passes(
        Database& db, const MessageThreadRow& thread, std::int64_t principal_id, bool principal_is_admin);

    // the writes the thread routes and the session tool make.

    // Who opened the thread, for seed_thread_participants. A struct (not a
    // bare id) so a different rule can widen it in one place.
    struct ThreadSeedOrigin
    {
        std::string origin_session_id; // the lineage's opening session ("" = none known)
    };

    // THE one place that decides the INITIAL
    // participants of a thread an agent opened with to="user" and no @mention
    // are every non-revoked ADMIN of the instance plus, when `origin`'s
    // session was launched from a paired device, that device's owner (when
    // not revoked). All added_by='origin', idempotent (an existing row keeps
    // its added_by / added_at). Returns the number of rows added now. An
    // unknown thread is an Error (FK), nothing written. Callers: the session
    // tool right after create_message_thread; explicit @mention invites
    // in the first message are the caller's own add_thread_participant calls.
    [[nodiscard]] std::expected<std::size_t, Error> seed_thread_participants(
        Database& db, std::string_view thread_id, const ThreadSeedOrigin& origin);

    // The thread-reply write, as ONE transaction (BEGIN IMMEDIATE ... COMMIT):
    // the replier is recorded as added_by='reply' (a new row; an existing
    // 'origin' / 'backfill' row is upgraded to 'reply' -- the seeded
    // participant now actively takes part; an existing 'mention' / 'reply' row
    // is kept), post_thread_message writes the reply row (it joins this
    // transaction), and every id in `mentioned_principal_ids` is added as
    // added_by='mention' with added_by_principal_id = the replier (existing
    // rows kept). Any failure rolls the whole unit back -- no participant
    // without the reply row, no reply row without its participants, and a
    // crash leaves neither. Same return as post_thread_message (nullopt = no
    // such thread, nothing written).
    [[nodiscard]] std::expected<std::optional<std::string>, Error> post_thread_reply_with_participants(
        Database& db, std::string_view thread_id, std::string_view text, const std::optional<MessageAuthor>& author,
        std::int64_t replier_principal_id, const std::vector<std::int64_t>& mentioned_principal_ids,
        const std::vector<ChannelAttachmentInput>& attachments = {}); // Stored with the row, same transaction

    // The write behind
    // POST /api/agent-sessions/:id/messages {newThread:true}, as ONE transaction
    // (BEGIN IMMEDIATE ... COMMIT): create_message_thread_from_user (origin =
    // `target_session_id`, first row user_to_agent by `author`), the sender
    // recorded as added_by='reply' (they are actively talking, not a seeded
    // reader), seed_thread_participants (the initial set: admins + the
    // target's launching device owner, 'origin'; an existing row is kept), and
    // every id in `mentioned_principal_ids` as 'mention' by the sender. Any
    // failure rolls the whole unit back -- no thread without its participants,
    // no participant without its thread.
    [[nodiscard]] std::expected<CreatedThread, Error> create_user_thread(
        Database& db, std::int64_t workspace_id, std::string_view target_session_id, std::string_view text, const MessageAuthor& author,
        const std::vector<std::int64_t>& mentioned_principal_ids,
        const std::vector<ChannelAttachmentInput>& attachments = {}); // The first row's files, same transaction
} // namespace kaarne::Storage
