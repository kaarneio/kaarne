// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The request side of channel
// attachments, shared by the human post route (ApiRoutes.cpp, POST
// /api/channels/:ch/posts) and the agent post path (session(action="message",
// to="#name")) so both apply ONE set of caps and ONE visible marker.
//
// Same caps as the images of a dashboard message (ApiRoutes.cpp kMaxImages /
// kMaxImageBase64Bytes): at most 6 files, 7 MB of base64 each. An entry that
// is not an object with a non-empty mediaType and data, a malformed media
// type, or more than 6 entries is a hard refusal (a client bug); an
// over-cap or non-base64 entry is DROPPED individually with a visible
// "[attachment not delivered: <name> (<reason>)]" line folded into the post
// text, so neither the readers nor the sender silently lose the fact that
// something was attached. The bytes are stored by append_channel_post
// (Storage::store_blob + a channel_attachment row); nothing here touches the
// database or a lock.

#include "kaarne/Storage/ChannelStore.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <expected>
#include <string>
#include <vector>

namespace kaarne::Mcp::Tools::channel_attachments
{
    inline constexpr std::size_t kChannelAttachmentsMax = 6;
    inline constexpr std::size_t kChannelAttachmentBase64Max = 7 * 1024 * 1024;

    struct DroppedChannelAttachment
    {
        std::string name;       // as given, may be empty
        std::string media_type;
        std::string reason;     // "too large" | "not valid base64"
    };

    struct ChannelAttachmentBatch
    {
        std::vector<Storage::ChannelAttachmentInput> accepted; // decoded, in request order
        std::vector<DroppedChannelAttachment> dropped;
    };

    // `items` = the request's `attachments` value (null / absent => empty
    // batch). The error string is the caller's 400 / invalid-params message.
    [[nodiscard]] std::expected<ChannelAttachmentBatch, std::string> parse_channel_attachments(const nlohmann::json& items);

    // `text` + one "\n[attachment not delivered: ...]" line per drop (no
    // leading newline when `text` is empty).
    [[nodiscard]] std::string fold_dropped_markers(std::string text, const std::vector<DroppedChannelAttachment>& dropped);

    // [{name, mediaType, reason}]
    [[nodiscard]] nlohmann::json dropped_json(const std::vector<DroppedChannelAttachment>& dropped);

    // The stored attachments of a post as clients see them:
    // [{n, name, mediaType, bytes, url}] -- `url` is the download route
    // (GET /api/channels/:ch/posts/:post/attachments/:n); `n` is 0-based.
    [[nodiscard]] nlohmann::json attachments_json(const Storage::ChannelPostRecord& post);
} // namespace kaarne::Mcp::Tools::channel_attachments
