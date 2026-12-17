// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

// The ONE mention resolver. Inbox threads and channels
// (ChannelStore::append_channel_post) call this same function, so the two
// shapes cannot drift on what "@x" means.
//
// Grammar:
//   @<principal-slug>      a human: resolves to a principal whose slug matches
//                          exactly, who holds a workspace_member row in the
//                          workspace (membership_role) and is not revoked.
//   @s:<session-id-prefix> an agent: resolves to the ONE agent_session of the
//                          workspace whose id equals it, else whose id starts
//                          with it. Two or more prefix matches = ambiguous =
//                          resolves nothing.
//   @s;<title-or-role>     an agent by NAME: the typed spelling
//                          of the channel composer's session picker. Matches
//                          the workspace's LIVE (status running) sessions whose
//                          role or title equals the text, else starts with it,
//                          case-insensitively. A rotated session's title or
//                          role counts for its lineage and resolves to the
//                          lineage's live head. Two or more distinct matches =
//                          ambiguous = resolves nothing (listed in `ambiguous`);
//                          exited/killed sessions never match by name.
//   A session found by id prefix is also redirected to the live head of its
//   rotation lineage (the lineage is the channel member_ref); with no live
//   head it stays the named session.
//   Roles (@verifier, @Chief) are not a mention kind and never resolve to a
//   session on their own; a token is only ever looked up as a principal slug,
//   a session id prefix or an explicit @s;<name>.
// An '@' starts a token only at the start of the text or after a character
// that is not a word character (ASCII letter/digit, '_', '-', '.', '@'), so an
// e-mail address never mentions anyone. The token is the following run of
// ASCII letters/digits, '_' and '-' (trailing '-' trimmed). Resolution never
// rewrites the text: an unresolved token simply stays plain text, and is
// listed in `unresolved` for the caller's diagnostics.
//
// `explicit_mentions` (an agent's mentions[] array) use the same grammar
// with the leading '@' optional: "alice", "@alice", "s:9f3c", "@s:9f3c". They
// are merged after the text's tokens and deduplicated with them.
namespace kaarne::Storage
{
    // At most this many DISTINCT tokens (text first, then explicit) are
    // looked up per call; further tokens are ignored (they stay plain text
    // and are not listed). Bounds the queries one message can cause.
    inline constexpr std::size_t kMaxMentionTokens = 64;

    struct ResolvedPrincipalMention
    {
        std::int64_t principal_id{};
        std::string slug;
    };

    struct ResolvedSessionMention
    {
        std::string session_id; // the session the token named
        std::string lineage_id; // its rotation lineage (its own id when it never rotated) = channel member_ref
    };

    // A token that matched several live sessions (or several id-prefix
    // sessions): it resolves nothing and is listed here so the caller can say
    // WHY. `token` is the normalized token, `session_ids` the
    // candidates (bounded, ordered by id).
    struct AmbiguousSessionMention
    {
        std::string token;
        std::vector<std::string> session_ids;
    };

    struct ResolvedMentions
    {
        std::vector<ResolvedPrincipalMention> principals; // first-seen order, unique by principal_id
        std::vector<ResolvedSessionMention> sessions;     // first-seen order, unique by lineage_id
        std::vector<std::string> unresolved;              // normalized tokens ("@bob", "@s:ab", "@s;Chief"), unique, first-seen order
        std::vector<AmbiguousSessionMention> ambiguous;   // the subset of `unresolved` that matched SEVERAL sessions
    };

    [[nodiscard]] std::expected<ResolvedMentions, Error> resolve_mentions(
        Database& db, std::int64_t workspace_id, std::string_view text, const std::vector<std::string>& explicit_mentions = {});
} // namespace kaarne::Storage
