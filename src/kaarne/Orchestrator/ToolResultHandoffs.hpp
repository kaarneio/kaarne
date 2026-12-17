// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The per-process-generation bookkeeping behind a Codex session's durable
// wait-result handoff.
//
// Lifecycle of one orchestrator(action="wait") / build(action="wait") call
// made BY a Codex session (ToolsOrchestrator.cpp / ToolsBuild.cpp drive it,
// through AgentSessionRegistry's open/reserve/prepare/close_tool_wait):
//   open    -> a registration ("<generation>:wait:<n>") bound to the owned
//              thread/turn; distinct per call and per process generation,
//              so an old guard can never close a newer wait.
//   reserve -> claims queued text from the session's receipt mailbox
//              (SessionDelivery's queue), at most 64 messages / 256 KiB
//              across every registration and unsettled receipt. Returns the
//              registration's complete reservation, earlier polls included.
//   prepare -> the exact MCP result the caller will publish: every reserved
//              text must appear exactly once across structuredContent's
//              messages + notifications. Each claim is transferred into a
//              dispatch_begun attempt (ToolResultDeliveryStore) BEFORE
//              anything is published, then _meta["io.kaarne/delivery"] is
//              attached. A failure publishes nothing; already-begun attempts
//              are retained and the owning worker ends the generation
//              (uncertain).
//   close   -> releases only the registration's unpublished claims (back to
//              the mailbox, immediately visible, order kept); idempotent.
// Settlement: the SessionDelivery worker persists each observed receipt and
// calls accepted(); an unsettled receipt past receipt_timeout fails the
// generation (tick), even while the child is alive.
//
// THREADING: no lock of its own. Every method is called with the owning
// SessionDelivery's protocol_dispatch_mutex_ held (worker loop and owner
// operations alike). It makes WriteQueue `.get()` calls, never takes any
// other lock, and is never called from the process reader thread, the
// WriteQueue writer thread or under AgentSessionRegistry::mutex_.

#include "kaarne/DeliveryReceipt.hpp"
#include "kaarne/Error.hpp"

#include <chrono>
#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    class WriteQueue;
}

namespace kaarne::Orchestrator
{
    class ToolResultHandoffs
    {
    public:
        using Clock = std::chrono::steady_clock;

        // `receipt_timeout` bounds both the receipt acknowledgement after a
        // prepare and the grace a registration keeps past its wait deadline
        // (the caller prepares its final response at that deadline).
        ToolResultHandoffs(Storage::WriteQueue& writer, std::string queue, std::string generation, std::chrono::milliseconds receipt_timeout);
        ~ToolResultHandoffs();
        ToolResultHandoffs(const ToolResultHandoffs&) = delete;
        ToolResultHandoffs& operator=(const ToolResultHandoffs&) = delete;

        // At most 64 concurrent registrations; `deadline - now` <= 30 min.
        [[nodiscard]] std::expected<std::string, Error> open(const ToolResultContext& context, Clock::time_point deadline, Clock::time_point now);
        [[nodiscard]] std::expected<std::vector<ToolWaitMessage>, Error> reserve(
            std::string_view handle, const ToolResultContext& context, Clock::time_point now);
        // Only text bodies are supported; a registration with nothing
        // reserved publishes `result` unchanged (no metadata, nothing bound).
        [[nodiscard]] std::expected<std::string, Error> prepare(
            std::string_view handle, const ToolResultContext& context, std::string_view result, Clock::time_point now);
        [[nodiscard]] std::expected<void, Error> close(std::string_view handle);
        // Releases registrations whose turn ended or whose grace expired;
        // fails (sticky) once an unsettled receipt is past its deadline.
        [[nodiscard]] std::expected<void, Error> tick(const std::optional<ToolResultContext>& context, Clock::time_point now);
        // Set once tick() expired a receipt, for the owner's
        // diagnostic line. Ids only -- never a token or a body. `attempt_id`
        // is the oldest of `expired` expired receipts (`pending` unsettled).
        struct ReceiptTimeout
        {
            std::string attempt_id;
            std::string thread_id;
            std::string turn_id;
            std::chrono::milliseconds elapsed{0};
            std::chrono::milliseconds limit{0};
            std::size_t expired = 0;
            std::size_t pending = 0;
        };
        [[nodiscard]] std::optional<ReceiptTimeout> receipt_timeout() const;
        // Called only after acceptance committed. Unknown/replayed IDs do nothing.
        void accepted(const std::vector<std::string>& ids);
        [[nodiscard]] bool has_open_windows() const;
        // Open registrations, unsettled receipts or a failure hold back the
        // next turn/start (its input would otherwise overtake them).
        [[nodiscard]] bool blocks_dispatch() const;
        [[nodiscard]] std::size_t pending_receipts() const;
        // Release unpublished reservations only. Begun attempts are recovered
        // by the delivery owner's exact-generation shutdown path. Bounded by
        // `bound` in total: the owner may be tearing down with its WriteQueue
        // already stopped (Mcp::Server's destructor stops it before the
        // registry member is destroyed), where a job is never serviced. A
        // claim not released in time turns visible again when its
        // visibility timeout ends; the Error says so.
        [[nodiscard]] std::expected<void, Error> stop(std::chrono::milliseconds bound = std::chrono::seconds(2));

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };
} // namespace kaarne::Orchestrator
