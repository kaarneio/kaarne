// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/MentionResolver.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The channel and channel_member tables' primitives (schema v102).
// A channel is named, workspace-scoped and public to its workspace; its name
// follows the workspace slug grammar and is unique per workspace (#name). A
// member is a human (a principal) or an agent session, keyed by the session's
// rotation LINEAGE so a successor keeps the membership and the read cursor.
//
// Mechanism, not policy (PrincipalStore.hpp's convention): who may create,
// join, archive or read is the caller's job (routes/tools).
// Posts, mentions and the read model are handled separately.
namespace kaarne::Storage
{
    // A channel name: the workspace slug grammar (is_valid_slug: lowercase
    // ASCII letters/digits and '-', starting with a letter or digit) and at
    // most kChannelNameMaxLength characters. The schema's CHECK enforces the
    // grammar again; the length cap is the store's.
    inline constexpr std::size_t kChannelNameMaxLength = 64;
    [[nodiscard]] bool is_valid_channel_name(std::string_view name);

    struct ChannelRecord
    {
        std::string channel_id; // 'chn_' + 32 hex
        std::int64_t workspace_id{};
        std::string name;
        std::string topic;                                  // empty = none
        std::optional<std::int64_t> created_by_principal_id; // nullopt = unknown, or that principal was deleted
        std::string created_at;                             // '%Y-%m-%dT%H:%M:%fZ'
        std::string archived_at;                            // empty = active
    };

    enum class CreateChannelStatus
    {
        Created,
        InvalidName, // is_valid_channel_name refused it
        NameTaken,   // another channel of the workspace (archived or not) has it
    };

    struct CreateChannelResult
    {
        CreateChannelStatus status{};
        std::optional<ChannelRecord> channel; // set exactly when status == Created
    };

    // Creates an active channel in `workspace_id`. Duplicate and invalid names
    // are answers (status), not Errors, so a route can map them to 409/400.
    // An unknown workspace or creator principal is an Error (FK). Does not
    // make the creator a member: join_channel does that.
    [[nodiscard]] std::expected<CreateChannelResult, Error> create_channel(
        Database& db, std::int64_t workspace_id, std::string_view name, std::string_view topic,
        std::optional<std::int64_t> created_by_principal_id);

    // nullopt (not an error) for an unknown id / name.
    [[nodiscard]] std::expected<std::optional<ChannelRecord>, Error> find_channel(Database& db, std::string_view channel_id);
    [[nodiscard]] std::expected<std::optional<ChannelRecord>, Error> find_channel_by_name(
        Database& db, std::int64_t workspace_id, std::string_view name);

    // Channels of the given workspaces (nullopt = every workspace, the admin
    // view; an empty set = none), ordered by workspace_id then name. Archived
    // channels only when include_archived.
    [[nodiscard]] std::expected<std::vector<ChannelRecord>, Error> list_channels(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, bool include_archived = false);

    // Sets archived_at = now. true = this call archived it; false (not an
    // error) = unknown id or already archived (the first archive time stays).
    [[nodiscard]] std::expected<bool, Error> archive_channel(Database& db, std::string_view channel_id);

    // Replaces the channel's topic ('' clears it). true = the channel exists
    // (PATCH /api/channels/:ch);
    // false (not an error) = unknown id. Length is the caller's to cap.
    [[nodiscard]] std::expected<bool, Error> set_channel_topic(Database& db, std::string_view channel_id, std::string_view topic);

    enum class ChannelMemberKind
    {
        Principal,
        Session,
    };

    enum class ChannelNotify
    {
        Mentions,
        All,
    };

    // A member's identity: kind + ref (principal_id as decimal text, or a
    // session lineage id). Build one with principal_member_key or
    // session_member_key, never by hand for a session.
    struct ChannelMemberKey
    {
        ChannelMemberKind kind{};
        std::string ref;
    };

    [[nodiscard]] ChannelMemberKey principal_member_key(std::int64_t principal_id);

    // The member key of `session_id`: its rotation lineage id
    // (agent_session.lineage_id, or the session's own id when it has none).
    // nullopt (not an error) for an unknown session.
    [[nodiscard]] std::expected<std::optional<ChannelMemberKey>, Error> session_member_key(Database& db, std::string_view session_id);

    // channel_member.added_by: how a member got in.
    // Join = it joined (or created the channel) itself; Added = a
    // Maintainer/admin added it; Mention = a HUMAN's @mention of a session
    // that was not a member (append_channel_post: otherwise
    // a human adds it). Pre-v122 rows read "" (unknown).
    enum class ChannelMemberAddedBy
    {
        Join,
        Added,
        Mention,
    };

    [[nodiscard]] std::string_view channel_member_added_by_text(ChannelMemberAddedBy added_by);

    // true = joined now; false = already a member (its notify, cursor and
    // added_by are kept). Refuses (Error, nothing written) an unknown or
    // archived channel, a malformed principal ref and an unknown principal.
    //
    // Cursor: a new member starts at the channel's newest
    // post, EXCEPT a SESSION member with UNDELIVERED mentions in the channel
    // (delivery 'none': recorded while it was not a member, not its own
    // posts, not deleted) -- its cursor starts just before the earliest of
    // them, so joining never hides the mention that invited it. Those rows
    // become 'no_live_session' (a member target nobody handed over), so a
    // later leave and re-join never rewinds to them again. Runs in the
    // caller's transaction when one is open, else in its own.
    [[nodiscard]] std::expected<bool, Error> join_channel(
        Database& db, std::string_view channel_id, const ChannelMemberKey& member, ChannelNotify notify = ChannelNotify::Mentions,
        ChannelMemberAddedBy added_by = ChannelMemberAddedBy::Join);

    // true = left now; false (not an error) = was not a member.
    [[nodiscard]] std::expected<bool, Error> leave_channel(Database& db, std::string_view channel_id, const ChannelMemberKey& member);

    struct ChannelMemberRecord
    {
        ChannelMemberKey member;
        ChannelNotify notify{};
        std::int64_t last_read_post_id{};
        std::string joined_at;
        std::string added_by; // "join" | "added" | "mention"; "" = a pre-v122 row (unknown)
    };

    // Members in join order (joined_at, then kind, then ref).
    [[nodiscard]] std::expected<std::vector<ChannelMemberRecord>, Error> list_channel_members(Database& db, std::string_view channel_id);

    // ---- Posts,
    // mentions, per-member cursors and the unified Inbox read model. Still
    // mechanism, not policy: who may post/read/delete is the caller's.
    //
    // join_channel (above) starts a NEW member's cursor at the channel's
    // newest post: joining does not turn the history into unread posts, and a
    // mention made before the member joined never counts as unread for it.

    // channel_mention.delivery. None = nothing is delivered to a session for
    // this row: every principal target (humans are pinged by the events/push
    // path) and every session that is NOT a member (recorded, never a
    // target). NoLiveSession = a member-session target that has
    // not been handed to a live session: what append_channel_post writes, and
    // what stays when the session is not live. Queued = handed to a live
    // session's queue (set after the post's transaction commits).
    enum class ChannelMentionDelivery
    {
        Queued,
        NoLiveSession,
        None,
    };

    [[nodiscard]] std::string_view channel_mention_delivery_text(ChannelMentionDelivery delivery);

    // Who writes a post, snapshotted on the row (sessions get deleted; the
    // v86 lesson). Principal: principal_id set (must exist). Session:
    // session_id = the posting iteration (must exist; its lineage decides
    // which posts are "own" for the member). role/title/device_id: the
    // posting-time snapshot, empty = NULL.
    struct ChannelPostAuthor
    {
        ChannelMemberKind kind{};
        std::optional<std::int64_t> principal_id;
        std::string session_id;
        std::string role;
        std::string title;
        std::string device_id;
    };

    struct ChannelMentionRecord
    {
        ChannelMemberKey target; // principal_id text, or the session LINEAGE id
        ChannelMentionDelivery delivery{};
    };

    // A file
    // carried by a post. The bytes live in the content-addressed blob table
    // (store_blob, idempotent); the channel_attachment row holds the id, the
    // display name, the media type and the byte count. `index` is the 0-based
    // position within the post (attachment_id order) -- the `:n` of
    // GET /api/channels/:ch/posts/:post/attachments/:n.
    //
    // No blob GC exists (AdminCli only wipes): deleting a channel cascades the
    // channel_attachment rows and leaves the blobs behind, exactly as the
    // images of a dashboard message do today.
    struct ChannelAttachmentRecord
    {
        std::int64_t attachment_id{};
        std::int64_t post_id{};
        int index{};
        std::string blob_id;
        std::string name;
        std::string media_type;
        std::int64_t bytes{};
    };

    // One decoded file handed to append_channel_post. `name` empty = the store
    // names it "attachment-<n>" (n 1-based); the name is stored sanitised
    // (path separators and control characters dropped, 255 bytes at most).
    struct ChannelAttachmentInput
    {
        std::string name;
        std::string media_type;
        std::string content; // decoded bytes
    };

    // Strict standard-alphabet base64 (padding required, no whitespace).
    // nullopt = malformed. Used by the HTTP route and the session tool alike.
    [[nodiscard]] std::optional<std::string> decode_attachment_base64(std::string_view base64);

    // The stored display name of the `ordinal`-th (1-based) attachment: control
    // characters and path separators dropped, at most 255 bytes, "attachment-<n>"
    // when nothing is left. The ONE rule channel posts and Inbox
    // thread replies share.
    [[nodiscard]] std::string attachment_display_name(std::string_view name, int ordinal);

    struct ChannelPostRecord
    {
        std::int64_t post_id{};
        std::string channel_id;
        ChannelMemberKind author_kind{};
        std::optional<std::int64_t> author_principal_id; // nullopt for a session post, or that principal was deleted
        std::string author_session_id;                   // empty for a principal post
        std::string author_role;
        std::string author_title;
        std::string author_device_id;
        std::string body; // markdown, verbatim; '' once deleted
        std::optional<std::int64_t> reply_to_post_id;
        std::string created_at; // '%Y-%m-%dT%H:%M:%fZ'
        std::string deleted_at; // empty = live
        std::vector<ChannelMentionRecord> mentions; // (target_kind, target_ref) order
        // attachment_id order; always empty for a deleted post (a tombstone
        // carries no files).
        std::vector<ChannelAttachmentRecord> attachments;
    };

    enum class AppendChannelPostStatus
    {
        Posted,
        UnknownChannel,
        Archived,
        EmptyBody,     // empty or whitespace only, and no attachment
        BadReplyTo,    // reply_to names no post of this channel
        UnknownAuthor, // principal/session missing, or the author shape is incomplete
    };

    struct AppendChannelPostResult
    {
        AppendChannelPostStatus status{};
        std::optional<ChannelPostRecord> post; // set exactly when status == Posted
        // Whom the post mentions, as resolved (resolve_mentions, MentionResolver.hpp)
        // against the channel's workspace. principal_targets: every resolved
        // human (a public channel always targets them, joined or not).
        // session_targets: the mentioned sessions that are MEMBERS of the
        // channel (delivery 'no_live_session' until they are queued) --
        // including joined_sessions. joined_sessions:
        // the subset a HUMAN author's mention just made members
        // (added_by 'mention', in the post's own transaction).
        // non_member_sessions: mentioned by an AGENT author and not members --
        // recorded with delivery 'none', never targeted, never added (the
        // agent-to-agent prompt-injection gate). unresolved: tokens that
        // stayed plain text.
        std::vector<ResolvedPrincipalMention> principal_targets;
        std::vector<ResolvedSessionMention> session_targets;
        std::vector<ResolvedSessionMention> joined_sessions;
        std::vector<ResolvedSessionMention> non_member_sessions;
        std::vector<std::string> unresolved;
        // The subset of `unresolved` that named several sessions.
        std::vector<AmbiguousSessionMention> ambiguous;
        // True when `client_post_id` named a post
        // this author already wrote in this channel -- `post` is that existing
        // post and NOTHING was written (no row, no mention rows, no join, no
        // attachment); every target list above stays empty, so a caller that
        // delivers from them wakes nobody a second time.
        bool duplicate = false;
    };

    // Max bytes / charset of a client_post_id (a uuid, or any [A-Za-z0-9_-] token).
    inline constexpr std::size_t kChannelClientPostIdMaxBytes = 64;
    [[nodiscard]] bool valid_channel_client_post_id(std::string_view id);

    // Writes the post and its channel_mention rows in ONE transaction (joins
    // the caller's when one is open). Mentions come from the body text and
    // `mentions` (an agent's explicit mentions[]), one grammar, one resolver.
    // Refusals are statuses, nothing written. Does not check that the author
    // is a member (that is the caller's gate) and does not deliver anything.
    // A PRINCIPAL author's mention of a session that is not a member adds it
    // (join_channel, added_by Mention, cursor before this post) in the same
    // transaction -- a human inviting an agent is an @mention away;
    // a SESSION author's never does.
    // `attachments`: each is stored via store_blob + a channel_attachment
    // row in the SAME transaction; the caller has already applied the caps.
    // A post may have no text when it carries at least one attachment.
    // `client_post_id` (empty = none, the
    // pre-v123 behaviour): an idempotency key per (channel, author). A second
    // call with the same key returns the first post with `duplicate` set and
    // writes nothing. An invalid key (valid_channel_client_post_id) is the
    // caller's to reject first; here it is treated as no key.
    [[nodiscard]] std::expected<AppendChannelPostResult, Error> append_channel_post(
        Database& db, std::string_view channel_id, const ChannelPostAuthor& author, std::string_view body,
        std::optional<std::int64_t> reply_to_post_id = std::nullopt, const std::vector<std::string>& mentions = {},
        const std::vector<ChannelAttachmentInput>& attachments = {}, std::string_view client_post_id = {});

    struct ChannelAttachmentContent
    {
        ChannelAttachmentRecord attachment;
        std::string content;
    };

    // The `index`-th (0-based) attachment of a live post of `channel_id`, with
    // its bytes. nullopt (not an error) for: an unknown post, a post of another
    // channel, a deleted post, an index out of range, or a blob row whose
    // bytes are gone.
    [[nodiscard]] std::expected<std::optional<ChannelAttachmentContent>, Error> read_channel_attachment(
        Database& db, std::string_view channel_id, std::int64_t post_id, int index);

    // nullopt for an unknown post id.
    [[nodiscard]] std::expected<std::optional<ChannelPostRecord>, Error> find_channel_post(Database& db, std::int64_t post_id);

    inline constexpr int kChannelPostPageMax = 50;

    // Paging by post id (exclusive bounds). after only: the oldest posts
    // newer than `after`; before only: the newest posts older than `before`;
    // neither: the newest posts; both: the oldest posts strictly between.
    // limit is clamped to 1..kChannelPostPageMax. Posts come oldest first.
    // `more`: further posts exist beyond the page in its reading direction
    // (newer for after-mode, older otherwise). Deleted posts are listed as
    // tombstones (body '', deleted_at set).
    struct ChannelPostQuery
    {
        std::optional<std::int64_t> after;
        std::optional<std::int64_t> before;
        int limit = kChannelPostPageMax;
    };

    struct ChannelPostPage
    {
        std::vector<ChannelPostRecord> posts;
        bool more{};
    };

    [[nodiscard]] std::expected<ChannelPostPage, Error> list_channel_posts(
        Database& db, std::string_view channel_id, const ChannelPostQuery& query = {});

    // Soft delete: deleted_at = now, body cleared; the row (and its mention
    // rows, for the audit) stay. true = deleted now; false (not an error) =
    // unknown post or already deleted.
    [[nodiscard]] std::expected<bool, Error> delete_channel_post(Database& db, std::int64_t post_id);

    // Moves `member`'s cursor to `through_post_id`, never backwards and never
    // past the channel's newest post. Returns the cursor after the call;
    // nullopt (not an error) when `member` is not a member of the channel.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> mark_channel_read(
        Database& db, std::string_view channel_id, const ChannelMemberKey& member, std::int64_t through_post_id);

    // Past `member`'s cursor: live posts not written by the member itself (a
    // session member's own posts = posts by ANY iteration of its lineage),
    // and the subset that mentions the member.
    struct ChannelUnreadCounts
    {
        std::int64_t unread{};
        std::int64_t mention_unread{};
    };

    // nullopt (not an error) when `member` is not a member of the channel.
    [[nodiscard]] std::expected<std::optional<ChannelUnreadCounts>, Error> channel_unread_counts(
        Database& db, std::string_view channel_id, const ChannelMemberKey& member);

    struct UnreadChannelMention
    {
        std::string channel_id;
        std::string channel_name;
        std::int64_t post_id{};
        std::string created_at;
    };

    // `member`'s unread mentions across every non-archived channel it is a
    // member of (the same rule as mention_unread), oldest first, at most
    // `limit` -- for a rotation successor's brief. Plus,
    // for a SESSION member key, its UNDELIVERED mentions (delivery 'none', not
    // its own posts, not deleted) in non-archived channels it is NOT a member
    // of -- what join_channel would place its cursor before.
    [[nodiscard]] std::expected<std::vector<UnreadChannelMention>, Error> list_unread_channel_mentions(
        Database& db, const ChannelMemberKey& member, int limit = 20);

    // How many UNDELIVERED mentions (delivery 'none', not its
    // own posts, not deleted) `member` -- a SESSION lineage -- has in
    // `channel_id` while it is NOT a member: the mention badge of a channel it
    // has not joined (session(channel op=list)). 0 for a member, for a
    // principal key and for an unknown channel.
    [[nodiscard]] std::expected<std::int64_t, Error> count_undelivered_channel_mentions(
        Database& db, std::string_view channel_id, const ChannelMemberKey& member);

    // Sets one mention row's delivery (after its delivery attempt).
    // false (not an error) = no such mention row.
    [[nodiscard]] std::expected<bool, Error> set_channel_mention_delivery(
        Database& db, std::int64_t post_id, const ChannelMemberKey& target, ChannelMentionDelivery delivery);

    // ---- The unified Inbox read model (threads + channels, one list). ----

    enum class InboxItemKind
    {
        Thread,
        Channel,
    };

    inline constexpr std::size_t kInboxPreviewMaxBytes = 160;

    struct InboxItem
    {
        InboxItemKind kind{};
        std::string id;    // thread_id | channel_id
        std::string title; // thread: the sender's title (else role); channel: its name
        std::string workspace_slug;
        std::int64_t unread{};
        std::int64_t mention_unread{}; // always 0 for a thread
        // thread: the viewer is a participant (false only for an admin's
        // bypass view); channel: the viewer is a member. A channel the viewer
        // has not joined carries no counts.
        bool joined{};
        std::string last_activity_at; // '%Y-%m-%dT%H:%M:%fZ'
        std::string preview;          // the newest message/live post, whitespace folded, at most kInboxPreviewMaxBytes (UTF-8 safe)
        std::string state;            // thread: "open" | "resolved"; channel: empty
    };

    // The viewer's unified Inbox: the threads list_visible_thread_summaries
    // returns for them (ThreadParticipantStore.hpp: participant-scoped, the
    // admin-bypass predicate decides it; at most `thread_limit`) plus
    // every non-archived channel of the viewer's workspaces (channels are
    // public), with counts only on joined ones. Ordered: items with
    // mention_unread first, then items with unread, then newest activity
    // (ties: kind, id). Empty for an unknown or revoked viewer. Read-only.
    [[nodiscard]] std::expected<std::vector<InboxItem>, Error> list_inbox_items(
        Database& db, std::int64_t viewer_principal_id, int thread_limit = 50);

    // ---- Hard delete.
    // Mechanism only: the route gates on admin (the admin hard-deletes).

    // What a hard delete removes (describe_channel_deletion: what it WOULD
    // remove; delete_channel: what it did). post_count = live posts (the ones
    // a reader sees); tombstone_count = soft-deleted post rows, removed too.
    // attachment_count = channel_attachment rows; blob_count = the distinct
    // blobs those rows name. The blob BYTES are never removed (no blob GC
    // exists; the blob table is content-addressed and may share a blob with a
    // dashboard image), so blob_count is what stays behind, possibly orphaned.
    struct ChannelDeletionSummary
    {
        std::int64_t post_count{};
        std::int64_t tombstone_count{};
        std::int64_t member_count{};
        std::int64_t mention_count{};
        std::int64_t attachment_count{};
        std::int64_t blob_count{};
    };

    // Read-only dry run. nullopt (not an error) for an unknown channel.
    [[nodiscard]] std::expected<std::optional<ChannelDeletionSummary>, Error> describe_channel_deletion(
        Database& db, std::string_view channel_id);

    // Deletes the channel with its members, posts, mentions and attachment
    // ROWS in ONE transaction (joins the caller's when one is open; children
    // are deleted explicitly, not left to the FK cascades). Archived channels
    // are deletable. nullopt (not an error) = unknown channel, nothing written.
    [[nodiscard]] std::expected<std::optional<ChannelDeletionSummary>, Error> delete_channel(Database& db, std::string_view channel_id);
} // namespace kaarne::Storage
