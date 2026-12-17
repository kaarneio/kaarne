// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The tool-result
// receipt codec and observer
// (orchestrator half; the Store half is ToolResultDeliveryStore).
//
// A Kaarne wait result that hands queued messages to a Codex child carries
// `_meta["io.kaarne/delivery"] = {version: 1, payloadSha256, receipts:
// [{id, token}, ...]}` (<= 64 receipts). The digest is SHA-256 over the
// canonical JSON (nlohmann's sorted-key dump) of {content,
// structuredContent?} -- never `_meta` -- so unrelated metadata a client adds
// does not change the binding, and any change to the delivered payload does.
// Parsing fails closed (unknown version, duplicate id/token, oversize batch,
// malformed field) and no error message ever quotes a token or body.

#include "kaarne/DeliveryReceipt.hpp"
#include "kaarne/Error.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    inline constexpr std::size_t kMaxToolResultReceipts = 64;
    inline constexpr std::string_view kToolResultReceiptMetaKey = "io.kaarne/delivery";

    // JSON is kept out of the public header. The producer merges this object
    // into an MCP result's _meta; it must not put receipts in prompt text.
    // Empty input returns {}. The consumer ignores unrelated metadata, but a
    // malformed Kaarne marker is an error, never a partially accepted batch.
    // Digest the full content + non-null structuredContent BEFORE attaching
    // metadata or applying any output truncation. Both producer and observer
    // use canonical JSON; unrelated _meta keys do not affect this binding.
    [[nodiscard]] std::expected<std::string, Error> tool_result_payload_digest(std::string_view result);
    [[nodiscard]] std::expected<std::string, Error> encode_tool_result_receipts(const ToolResultReceiptBatch& batch);
    [[nodiscard]] std::expected<std::optional<ToolResultReceiptBatch>, Error> decode_tool_result_receipts(std::string_view meta);

    // Receipt-timeout diagnostics: why an item/completed
    // mcpToolCall of the configured Kaarne server produced no receipt. These
    // frames are ignored by design (policy unchanged); counting them is what
    // separates "Codex never emitted it" from "it came without the marker" at
    // a timeout. MissingMeta alone is not an anomaly: a wait that reserved
    // nothing publishes no marker. A non-wait call is NotWait whatever its
    // status, so the other three describe wait results only.
    enum class ToolResultFrameIgnored
    {
        NotCompleted,
        Error,
        MissingMeta,
        NotWait,
    };

    // What one item/completed frame looked like. Bounded, sanitized identifiers
    // only -- never a receipt token, a result or a message body.
    struct ToolResultFrameFacts
    {
        std::string thread_id;
        std::string turn_id;
        std::string item_id;
        std::string type;
        std::string tool;
        std::string action;
        std::string status;
        bool has_receipt_marker = false;
        std::optional<ToolResultFrameIgnored> ignored;
    };

    struct ToolResultFramesIgnored
    {
        std::uint64_t not_completed = 0;
        std::uint64_t error = 0;
        std::uint64_t missing_meta = 0;
        std::uint64_t not_wait = 0;
    };

    // One adapter's counters since its spawn, plus the newest item/completed
    // seen on its own thread (any item type).
    struct ToolResultReceiptDiagnostics
    {
        ToolResultFramesIgnored ignored;
        std::optional<ToolResultFrameFacts> last_item_completed;
        std::chrono::steady_clock::time_point last_item_completed_at{};
    };

    // Folds one observed frame into `diagnostics`; `owned_thread` decides
    // whether it becomes the last item seen.
    void note_tool_result_frame(ToolResultReceiptDiagnostics& diagnostics, ToolResultFrameFacts facts, std::string_view owned_thread,
        std::chrono::steady_clock::time_point now);

    // A completed MCP call from the configured Kaarne server is evidence that
    // the harness client received this result, not that the model acted on it.
    // No marker / another server or tool / unsuccessful call => empty vector.
    // Only orchestrator(action="wait") and build results qualify. Thread/turn/
    // generation and token matching still belong to the owner/Store.
    // `facts` (optional) is filled for any parsed item/completed, whatever the
    // outcome; it never changes the result.
    [[nodiscard]] std::expected<std::vector<ToolResultReceiptEvent>, Error> observe_tool_result_receipts(
        std::string_view notification, std::string_view kaarne_server, std::string_view owned_thread, ToolResultFrameFacts* facts = nullptr);
} // namespace kaarne::Orchestrator
