// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <string>
#include <vector>

namespace kaarne
{
    struct ToolResultContext
    {
        std::string thread_id;
        std::string turn_id;
        bool operator==(const ToolResultContext&) const = default;
    };

    struct ToolWaitMessage
    {
        std::string id;
        std::string text;
        std::string from;      // the row's stored origin; "" = unknown
        std::string thread_id; // "" = not a thread reply
    };

    // Shared Store/protocol value, independent of any harness. A receipt is
    // meaningful only with the owning queue, process generation and turn.
    struct DeliveryReceipt
    {
        std::string message_id;
        std::string token;
        bool operator==(const DeliveryReceipt&) const = default;
    };

    struct ToolResultReceiptBatch
    {
        std::string payload_sha256;
        std::vector<DeliveryReceipt> receipts;
    };

    struct ToolResultReceiptEvent
    {
        std::string thread_id;
        std::string turn_id;
        std::string item_id;
        ToolResultReceiptBatch batch;
    };
} // namespace kaarne
