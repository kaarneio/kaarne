// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Store half of
// the tool-result delivery rewrite. The orchestrator half (receipt
// metadata encoding, the Codex harness observing item/completed) lives
// elsewhere.

#include "kaarne/DeliveryReceipt.hpp"
#include "kaarne/Storage/DeliveryAttemptStore.hpp"

#include <optional>
#include <string>

// kaarne::DeliveryReceipt (the shared Store/protocol value -- meaningful only
// with the owning queue, process generation and turn) is defined once, in
// kaarne/DeliveryReceipt.hpp; this store includes it instead of keeping its
// own copy: a translation unit
// needing both this store and the SessionHarness receipt types otherwise
// failed with a redefinition. Header-only, no behaviour change.

namespace kaarne::Storage
{
    // Commit the fenced mailbox-to-attempt transfer before including the body
    // or receipt in an external tool response. This is the same neutral store
    // as turn-start delivery, with a distinct receipt token ("tr_" + 64 hex)
    // as request_id. Nullopt = stale claim. Caller supplies the owned
    // process/thread/turn, never scope values asserted by the untrusted tool
    // arguments. payload_sha256 (64 lowercase hex) binds the entire response
    // containing this message. Its correlation is stored in detail
    // ("tool-result-sha256:<digest>") until settlement; do not overwrite it
    // while dispatch_begun. The publisher owns verifying that its response
    // actually includes the claimed body before performing this transfer.
    [[nodiscard]] std::expected<std::optional<DeliveryReceipt>, Error> begin_tool_result_delivery(
        Database& db, std::string_view queue, std::string_view message_id, std::int64_t received,
        std::string_view generation, std::string_view thread_id, std::string_view turn_id,
        std::string_view payload_sha256);

    // Only an observed client receipt from the configured server/tool may call
    // this. Generation, queue, token, thread, turn and payload digest all fence
    // the transition. A late receipt cannot revive rejected/uncertain/resolved
    // attempts. False also covers duplicates already reaped by normal idle
    // maintenance. On success the digest correlation in detail is cleared.
    [[nodiscard]] std::expected<bool, Error> accept_tool_result_delivery(
        Database& db, std::string_view queue, std::string_view generation, std::string_view thread_id,
        std::string_view turn_id, std::string_view payload_sha256, const DeliveryReceipt& receipt);
} // namespace kaarne::Storage
