// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// attachments of an Inbox thread row.
// A thread message is a `mailbox` row (TEXT id, queue "thread:<id>"); its
// files live in thread_attachment (mailbox_id FK mailbox(id) ON DELETE
// CASCADE, n 0-based, blob_id into the content-addressed blob table, name,
// media_type, bytes) -- the same shape and caps as channel_attachment
// (ChannelStore.hpp), so a reader sees one JSON form for both:
// attachments[{n, name, mediaType, bytes, url}].

#include "kaarne/Error.hpp"
#include "kaarne/Storage/ChannelStore.hpp" // ChannelAttachmentInput (decoded bytes)
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    struct ThreadAttachmentRecord
    {
        std::string mailbox_id;
        int index{}; // n, 0-based, request order
        std::string blob_id;
        std::string name;
        std::string media_type;
        std::int64_t bytes{};
    };

    // Stores each attachment's bytes (store_blob, idempotent) and one
    // thread_attachment row per file, n = 0.. in order. Joins the caller's
    // transaction (post_thread_reply_with_participants / create_user_thread
    // call it inside theirs); never opens one of its own.
    [[nodiscard]] std::expected<void, Error> insert_thread_attachments(
        Database& db, std::string_view mailbox_id, const std::vector<ChannelAttachmentInput>& attachments);

    // Every attachment of every row of `thread_id`, keyed by mailbox id, each
    // list in n order. A row without attachments has no key.
    [[nodiscard]] std::expected<std::unordered_map<std::string, std::vector<ThreadAttachmentRecord>>, Error> list_thread_attachments(
        Database& db, std::string_view thread_id);

    struct ThreadAttachmentContent
    {
        ThreadAttachmentRecord attachment;
        std::string content;
    };

    // The n-th attachment of message `mailbox_id` of thread `thread_id`, with
    // its bytes. nullopt (not an error) for an unknown message, a message of
    // another thread, an index out of range, or a blob whose bytes are gone.
    [[nodiscard]] std::expected<std::optional<ThreadAttachmentContent>, Error> read_thread_attachment(
        Database& db, std::string_view thread_id, std::string_view mailbox_id, int index);
} // namespace kaarne::Storage
