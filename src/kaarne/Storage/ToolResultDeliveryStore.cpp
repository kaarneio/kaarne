// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/ToolResultDeliveryStore.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <algorithm>

// Rewrite of
// the codex-harness branch's ToolResultDeliveryStore.cpp.

namespace kaarne::Storage
{
    namespace
    {
        constexpr std::string_view kDigestDetailPrefix = "tool-result-sha256:";
        constexpr std::string_view kTokenPrefix = kToolResultRequestIdPrefix;

        [[nodiscard]] bool valid_digest(std::string_view value)
        {
            return value.size() == 64 &&
                   std::all_of(value.begin(), value.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        }

        [[nodiscard]] std::string digest_detail(std::string_view payload_sha256)
        {
            return std::string(kDigestDetailPrefix) + std::string(payload_sha256);
        }
    } // namespace

    std::expected<std::optional<DeliveryReceipt>, Error> begin_tool_result_delivery(
        Database& db, std::string_view queue, std::string_view message_id, std::int64_t received,
        std::string_view generation, std::string_view thread_id, std::string_view turn_id,
        std::string_view payload_sha256)
    {
        if (thread_id.empty() || turn_id.empty() || !valid_digest(payload_sha256))
            return std::unexpected(Error{0, "Tool-result delivery requires an owned thread, turn and payload digest"});
        DeliveryReceipt receipt{std::string(message_id), {}};
        {
            // "tr_" + 64 lowercase hex (ToolResultReceipt.cpp's valid()): two {NEWID()} halves --
            // SQLite lower(hex(randomblob(16))) each, Postgres has no randomblob.
            auto token = Statement::create(db, "SELECT 'tr_' || {NEWID()} || {NEWID()}");
            if (!token)
                return std::unexpected(token.error());
            if (auto r = token->step(); !r)
                return std::unexpected(r.error());
            receipt.token = token->column_text(0);
        }
        auto begun = begin_delivery_attempt(db, queue, message_id, received, generation, receipt.token, thread_id,
                                            turn_id, digest_detail(payload_sha256));
        if (!begun)
            return std::unexpected(begun.error());
        if (!*begun)
            return std::optional<DeliveryReceipt>{};
        return std::optional<DeliveryReceipt>{std::move(receipt)};
    }

    std::expected<bool, Error> accept_tool_result_delivery(Database& db, std::string_view queue,
                                                           std::string_view generation, std::string_view thread_id,
                                                           std::string_view turn_id, std::string_view payload_sha256,
                                                           const DeliveryReceipt& receipt)
    {
        if (queue.empty() || generation.empty() || thread_id.empty() || turn_id.empty() ||
            !valid_digest(payload_sha256) || receipt.message_id.empty() ||
            receipt.token.size() != kTokenPrefix.size() + 64 || !receipt.token.starts_with(kTokenPrefix) ||
            !valid_digest(std::string_view(receipt.token).substr(kTokenPrefix.size())))
            return std::unexpected(Error{0, "Tool-result receipt requires complete ownership and correlation"});
        auto update = Statement::create(db, R"sql(
            UPDATE delivery_attempt SET state='accepted', detail='', updated={NOW_ISO}
            WHERE queue=?1 AND id=?2 AND generation=?3 AND request_id=?4
                AND thread_id=?5 AND turn_id=?6 AND detail=?7 AND state='dispatch_begun'
            RETURNING id
        )sql");
        if (!update)
            return std::unexpected(update.error());
        if (auto r = update->bind(1, queue); !r)
            return std::unexpected(r.error());
        if (auto r = update->bind(2, receipt.message_id); !r)
            return std::unexpected(r.error());
        if (auto r = update->bind(3, generation); !r)
            return std::unexpected(r.error());
        if (auto r = update->bind(4, receipt.token); !r)
            return std::unexpected(r.error());
        if (auto r = update->bind(5, thread_id); !r)
            return std::unexpected(r.error());
        if (auto r = update->bind(6, turn_id); !r)
            return std::unexpected(r.error());
        const std::string detail = digest_detail(payload_sha256);
        if (auto r = update->bind(7, detail); !r)
            return std::unexpected(r.error());
        auto row = update->step();
        if (!row)
            return std::unexpected(row.error());
        if (!*row)
            return false;
        // Step through DONE so an implicit-transaction commit error is visible
        // before the caller may report success (not hidden in finalization).
        if (auto done = update->step(); !done)
            return std::unexpected(done.error());
        return true;
    }
} // namespace kaarne::Storage
