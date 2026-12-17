// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The harness-neutral user-message envelope and its reader.
//
// The per-session adapter chooses
// the stored body (SessionHarness::store_message). The Claude adapter keeps
// storing today's stream-json line byte for byte; only a non-Claude adapter
// (Codex) stores the neutral envelope written here. The READER below is
// used everywhere a stored body is interpreted (wait-window drains, the
// Claude adapter's encode_message), so either format may sit in a queue.
// A Claude flip to the envelope is a later step, behind the
// downgrade guard: an older binary does not understand an envelope.

#include "kaarne/Error.hpp"

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    // An image the sender pasted alongside its text (image-paste plan).
    // Moved here from ClaudeHarness.hpp (which still includes
    // this header, so every existing caller compiles unchanged).
    struct UserImageAttachment
    {
        std::string media_type;
        std::string data; // base64
        std::string name; // display metadata only, never harness instructions
    };

    struct UserMessage
    {
        std::string text;
        std::vector<UserImageAttachment> images;
    };

    // The only envelope version this binary writes and reads.
    inline constexpr int kUserMessageVersion = 1;

    // Durable Kaarne envelope: {"kaarneMessageVersion":1,"text":...,
    // "images":[{"media_type","data","name"}]}, plus "from"/"threadId" when the
    // sender is known (with_stored_origin). No harness request, Codex thread or
    // turn id -- serialized intent, not a wire frame. "kaarneMessageVersion" is the
    // one version key, written and read. An envelope whose version
    // key has another spelling (a top-level key ending in "MessageVersion") is
    // refused by every reader; next to the one key it is an unknown member.
    [[nodiscard]] std::string store_user_message(std::string_view text, const std::vector<UserImageAttachment>& images = {});

    // Reads a version-1 envelope or a legacy Claude stream-json user line.
    // An unknown version or a malformed field fails closed: no partial
    // message is ever returned, and the error never quotes stored text.
    [[nodiscard]] std::expected<UserMessage, Error> read_user_message(std::string_view stored);

    // True when `stored` is (claims to be) a neutral envelope -- a top-level key
    // ending in "MessageVersion" ("kaarneMessageVersion", or another spelling that
    // read_user_message refuses), or a body that is not valid JSON but carries such
    // a quoted key name. Never true for a legacy Claude line:
    // inside a JSON string a quote is escaped, so a sender's text cannot
    // spell the bare quoted key. Cheap pre-check (substring scan) before any
    // parse, so legacy bodies with large base64 images are not parsed.
    [[nodiscard]] bool is_user_message_envelope(std::string_view stored);

    // Wait-window classifier (FollowUpQueue::drain_text_only): the text of a
    // text-only message, in either format; nullopt for an image-bearing,
    // malformed or unknown-version body (left queued).
    [[nodiscard]] std::optional<std::string> stored_text_only_message(std::string_view stored);

    // Who a stored message is from, kept
    // on the body so it outlives the process that took the send: a wait reads it
    // back from the row, and a discarded attempt's row still has it. Structured
    // envelope fields only, never parsed out of the text, so a sender cannot
    // forge them. An older binary ignores the two keys.
    struct StoredMessageOrigin
    {
        std::string from;      // "user" | a sender session id | "" = unknown
        std::string thread_id; // message_thread id; "" = not a thread reply
        [[nodiscard]] bool empty() const { return from.empty() && thread_id.empty(); }
    };

    // `stored` with the origin added. Unchanged, byte for byte, for an empty
    // origin or anything but a valid envelope (a Claude stream-json line).
    [[nodiscard]] std::string with_stored_origin(std::string stored, const StoredMessageOrigin& origin);

    // The origin of a stored body; empty for a legacy line, a malformed body or
    // a non-string field.
    [[nodiscard]] StoredMessageOrigin stored_message_origin(std::string_view stored);
} // namespace kaarne::Orchestrator
