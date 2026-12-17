// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/ToolResultHandoffs.hpp"

// See ToolResultHandoffs.hpp. Ported from
// kaarne/codex-harness; differences from the branch:
//   * a registration keeps `receipt_timeout` of grace past its wait deadline
//     (the branch refused a prepare made AT the deadline, i.e. every
//     timed-out wait's final response);
//   * a registration with nothing reserved publishes its result unchanged
//     (the tip's WaitInbound re-delivery renders unreserved messages);
//   * a head row that cannot be reserved (an image, an unknown body, an
//     over-budget body) stops reservation for that registration instead of
//     being claimed and released again on every poll tick.

#include "kaarne/Orchestrator/ToolResultReceipt.hpp"
#include "kaarne/Orchestrator/UserMessage.hpp"
#include "kaarne/Storage/Mailbox.hpp"
#include "kaarne/Storage/ToolResultDeliveryStore.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <future>
#include <map>

namespace kaarne::Orchestrator
{
    namespace
    {
        using Json = nlohmann::json;

        constexpr std::size_t kMaxBytes = 256 * 1024;
        constexpr std::size_t kMaxWindows = 64;
        constexpr std::size_t kMaxResultBytes = 512 * 1024;
        constexpr auto kMaxWait = std::chrono::minutes(30);
        constexpr int kMaxReceive = 1'000'000;

        [[nodiscard]] Error invalid()
        {
            return Error{.code = 0, .message = "Tool-result handoff no longer owns this wait registration"};
        }
        [[nodiscard]] Error bad_result()
        {
            return Error{.code = 0, .message = "Tool result must contain every reserved message exactly once"};
        }
    } // namespace

    struct ToolResultHandoffs::Impl
    {
        struct Reserved
        {
            Storage::MailboxMessage claim;
            std::string text;
            StoredMessageOrigin origin;
        };
        struct Window
        {
            ToolResultContext context;
            Clock::time_point expires; // wait deadline + receipt_timeout grace
            std::vector<Reserved> messages;
            bool head_blocked = false;
        };
        struct Pending
        {
            Clock::time_point deadline;
            std::size_t bytes = 0;
            // What the receipt-timeout diagnostic names.
            Clock::time_point prepared{};
            std::string thread_id;
            std::string turn_id;
        };

        Impl(Storage::WriteQueue& writer_in, std::string queue_in, std::string generation_in, std::chrono::milliseconds receipt_timeout_in)
            : writer(writer_in), queue(std::move(queue_in)), generation(std::move(generation_in)), receipt_timeout(receipt_timeout_in)
        {
        }

        Storage::WriteQueue& writer;
        std::string queue;
        std::string generation;
        std::chrono::milliseconds receipt_timeout;
        std::map<std::string, Window, std::less<>> windows;
        std::map<std::string, Pending, std::less<>> pending;
        std::size_t count = 0;
        std::size_t bytes = 0;
        std::uint64_t next = 0;
        bool stopped = false;
        std::optional<Error> failure;
        std::optional<ToolResultHandoffs::ReceiptTimeout> timed_out;

        // `deadline` set = the stop() path: wait at most until then (the
        // owner may be tearing down with its WriteQueue already stopped, where
        // a job is never serviced). An unreleased claim is not lost: it turns
        // visible again when its visibility timeout ends.
        [[nodiscard]] std::expected<void, Error> release_claim(
            const Storage::MailboxMessage& claim, std::optional<Clock::time_point> deadline = std::nullopt)
        {
            // Fenced on id + received: a claim that was already moved or
            // re-claimed is a harmless no-op (false), never a second row.
            // Captured by value: an abandoned (bounded) wait must not leave
            // the queued job pointing at this frame.
            auto future = writer.submit([queue_name = queue, id = claim.id, received = claim.received](Storage::Database& db) {
                return Storage::mailbox_extend(db, queue_name, id, received, std::chrono::milliseconds(0));
            });
            if (deadline && future.wait_until(*deadline) != std::future_status::ready)
            {
                return std::unexpected(Error{.code = 0, .message = "Tool-wait claim release did not complete in time"});
            }
            auto released = future.get();
            if (!released)
            {
                return std::unexpected(released.error());
            }
            return {};
        }

        [[nodiscard]] std::expected<void, Error> release(Window& window, std::optional<Clock::time_point> deadline = std::nullopt)
        {
            // Oldest first, so the rows regain their original order.
            while (!window.messages.empty())
            {
                const auto& message = window.messages.front();
                if (auto released = release_claim(message.claim, deadline); !released)
                {
                    return released;
                }
                --count;
                bytes -= message.claim.body.size();
                window.messages.erase(window.messages.begin());
            }
            return {};
        }

        [[nodiscard]] std::expected<Window*, Error> owned(std::string_view handle, const ToolResultContext& context, Clock::time_point now)
        {
            if (failure)
            {
                return std::unexpected(*failure);
            }
            auto it = windows.find(handle);
            if (stopped || it == windows.end() || it->second.context != context || now >= it->second.expires)
            {
                return std::unexpected(invalid());
            }
            return &it->second;
        }
    };

    ToolResultHandoffs::ToolResultHandoffs(
        Storage::WriteQueue& writer, std::string queue, std::string generation, std::chrono::milliseconds receipt_timeout)
        : impl_(std::make_unique<Impl>(writer, std::move(queue), std::move(generation), receipt_timeout))
    {
    }

    ToolResultHandoffs::~ToolResultHandoffs() = default;

    std::expected<std::string, Error> ToolResultHandoffs::open(const ToolResultContext& context, Clock::time_point deadline, Clock::time_point now)
    {
        auto& s = *impl_;
        if (s.failure)
        {
            return std::unexpected(*s.failure);
        }
        if (s.stopped || s.queue.empty() || s.generation.empty() || context.thread_id.empty() || context.turn_id.empty() || deadline <= now
            || deadline - now > kMaxWait || s.receipt_timeout <= std::chrono::milliseconds(0))
        {
            return std::unexpected(invalid());
        }
        if (s.windows.size() >= kMaxWindows)
        {
            return std::unexpected(Error{.code = 0, .message = "Too many concurrent tool waits"});
        }
        std::string handle = s.generation + ":wait:" + std::to_string(++s.next);
        s.windows.emplace(handle, Impl::Window{.context = context, .expires = deadline + s.receipt_timeout, .messages = {}});
        return handle;
    }

    std::expected<std::vector<ToolWaitMessage>, Error> ToolResultHandoffs::reserve(
        std::string_view handle, const ToolResultContext& context, Clock::time_point now)
    {
        auto& s = *impl_;
        auto owned = s.owned(handle, context, now);
        if (!owned)
        {
            return std::unexpected(owned.error());
        }
        auto& window = **owned;
        while (!window.head_blocked && s.count < kMaxToolResultReceipts && s.bytes < kMaxBytes)
        {
            // Visible again only after this registration (and its receipt
            // grace) could no longer publish it; publication still checks
            // the fence (id + received) in begin_tool_result_delivery.
            const auto visibility = std::chrono::duration_cast<std::chrono::milliseconds>(window.expires - now) + s.receipt_timeout;
            auto claim = s.writer.submit([&](Storage::Database& db) { return Storage::mailbox_receive(db, s.queue, visibility, kMaxReceive); }).get();
            if (!claim)
            {
                return std::unexpected(claim.error());
            }
            if (!claim->has_value())
            {
                break;
            }
            auto text = stored_text_only_message((**claim).body);
            if (!text || (**claim).body.size() > kMaxBytes - s.bytes)
            {
                // Preserve ordering and attachments: never return a lossy
                // pointer or truncate a body just to fit the receipt bound.
                // The row (and everything behind it) waits for the next turn.
                if (auto released = s.release_claim(**claim); !released)
                {
                    return std::unexpected(released.error());
                }
                window.head_blocked = true;
                break;
            }
            ++s.count;
            s.bytes += (**claim).body.size();
            auto origin = stored_message_origin((**claim).body);
            window.messages.push_back(Impl::Reserved{.claim = std::move(**claim), .text = std::move(*text), .origin = std::move(origin)});
        }
        std::vector<ToolWaitMessage> result;
        result.reserve(window.messages.size());
        for (const auto& message : window.messages)
        {
            result.push_back(
                ToolWaitMessage{.id = message.claim.id, .text = message.text, .from = message.origin.from, .thread_id = message.origin.thread_id});
        }
        return result;
    }

    std::expected<std::string, Error> ToolResultHandoffs::prepare(
        std::string_view handle, const ToolResultContext& context, std::string_view result, Clock::time_point now)
    {
        auto& s = *impl_;
        auto owned = s.owned(handle, context, now);
        if (!owned)
        {
            return std::unexpected(owned.error());
        }
        auto& window = **owned;
        if (result.size() > kMaxResultBytes)
        {
            return std::unexpected(Error{.code = 0, .message = "Tool-result payload exceeds its byte limit"});
        }
        try
        {
            Json response = Json::parse(result);
            if (!response.is_object()
                || (response.contains("_meta") && (!response.at("_meta").is_object() || response.at("_meta").contains(kToolResultReceiptMetaKey))))
            {
                return std::unexpected(bad_result());
            }
            if (window.messages.empty())
            {
                // Nothing reserved: nothing to bind, nothing to transfer.
                s.windows.erase(std::string(handle));
                return response.dump();
            }
            auto digest = tool_result_payload_digest(result);
            if (!digest)
            {
                return std::unexpected(bad_result());
            }
            const auto& structured = response.at("structuredContent");
            if (!structured.is_object())
            {
                return std::unexpected(bad_result());
            }
            std::vector<std::string> actual;
            for (const auto* key : {"messages", "notifications"})
            {
                if (!structured.contains(key))
                {
                    continue;
                }
                const auto& entries = structured.at(key);
                if (!entries.is_array())
                {
                    return std::unexpected(bad_result());
                }
                for (const auto& entry : entries)
                {
                    if (entry.is_string())
                    {
                        actual.push_back(entry.get<std::string>());
                    }
                    else if (std::string_view(key) == "messages" && entry.is_object() && entry.contains("text") && entry.at("text").is_string()
                        && (!entry.contains("attachments") || (entry.at("attachments").is_array() && entry.at("attachments").empty())))
                    {
                        actual.push_back(entry.at("text").get<std::string>());
                    }
                    else
                    {
                        return std::unexpected(bad_result());
                    }
                }
            }
            std::vector<std::string> expected;
            expected.reserve(window.messages.size());
            for (const auto& message : window.messages)
            {
                expected.push_back(message.text);
            }
            std::sort(actual.begin(), actual.end());
            std::sort(expected.begin(), expected.end());
            if (actual != expected)
            {
                return std::unexpected(bad_result());
            }
            ToolResultReceiptBatch batch{.payload_sha256 = *digest, .receipts = {}};
            // Each transfer commits on its own. On a partial failure nothing
            // is published; begun rows stay outside the mailbox and the
            // owner ends this generation with an uncertain outcome.
            while (!window.messages.empty())
            {
                const auto& message = window.messages.front();
                auto receipt = s.writer
                                   .submit([&](Storage::Database& db) {
                                       return Storage::begin_tool_result_delivery(db, s.queue, message.claim.id, message.claim.received,
                                           s.generation, context.thread_id, context.turn_id, *digest);
                                   })
                                   .get();
                if (!receipt || !receipt->has_value())
                {
                    s.failure = receipt ? invalid() : receipt.error();
                    return std::unexpected(*s.failure);
                }
                s.pending.emplace(message.claim.id, Impl::Pending{.deadline = now + s.receipt_timeout,
                                                        .bytes = message.claim.body.size(),
                                                        .prepared = now,
                                                        .thread_id = context.thread_id,
                                                        .turn_id = context.turn_id});
                batch.receipts.push_back(std::move(**receipt));
                window.messages.erase(window.messages.begin());
            }
            auto meta = encode_tool_result_receipts(batch);
            if (!meta)
            {
                s.failure = meta.error();
                return std::unexpected(*s.failure);
            }
            if (!response.contains("_meta"))
            {
                response["_meta"] = Json::object();
            }
            response["_meta"].update(Json::parse(*meta));
            s.windows.erase(std::string(handle));
            return response.dump();
        }
        catch (const Json::exception&)
        {
            return std::unexpected(bad_result());
        }
    }

    std::expected<void, Error> ToolResultHandoffs::close(std::string_view handle)
    {
        auto& s = *impl_;
        auto it = s.windows.find(handle);
        if (it == s.windows.end())
        {
            return {}; // idempotent; never touches another registration
        }
        if (auto released = s.release(it->second); !released)
        {
            return released;
        }
        s.windows.erase(it);
        return {};
    }

    std::expected<void, Error> ToolResultHandoffs::tick(const std::optional<ToolResultContext>& context, Clock::time_point now)
    {
        auto& s = *impl_;
        if (s.failure)
        {
            return std::unexpected(*s.failure);
        }
        const auto oldest = std::min_element(s.pending.begin(), s.pending.end(),
            [](const auto& a, const auto& b) { return a.second.deadline < b.second.deadline; });
        if (oldest != s.pending.end() && now >= oldest->second.deadline)
        {
            s.timed_out = ReceiptTimeout{
                .attempt_id = oldest->first,
                .thread_id = oldest->second.thread_id,
                .turn_id = oldest->second.turn_id,
                .elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - oldest->second.prepared),
                .limit = s.receipt_timeout,
                .expired = static_cast<std::size_t>(
                    std::count_if(s.pending.begin(), s.pending.end(), [&](const auto& entry) { return now >= entry.second.deadline; })),
                .pending = s.pending.size()};
            s.failure = Error{.code = 0, .message = "Tool-result receipt timed out; delivery outcome is uncertain"};
            return std::unexpected(*s.failure);
        }
        for (auto it = s.windows.begin(); it != s.windows.end();)
        {
            if (!context || it->second.context != *context || now >= it->second.expires)
            {
                if (auto released = s.release(it->second); !released)
                {
                    return released;
                }
                it = s.windows.erase(it);
            }
            else
            {
                ++it;
            }
        }
        return {};
    }

    std::optional<ToolResultHandoffs::ReceiptTimeout> ToolResultHandoffs::receipt_timeout() const
    {
        return impl_->timed_out;
    }

    void ToolResultHandoffs::accepted(const std::vector<std::string>& ids)
    {
        auto& s = *impl_;
        for (const auto& id : ids)
        {
            if (auto it = s.pending.find(id); it != s.pending.end())
            {
                --s.count;
                s.bytes -= it->second.bytes;
                s.pending.erase(it);
            }
        }
    }

    bool ToolResultHandoffs::has_open_windows() const
    {
        return !impl_->stopped && !impl_->failure && !impl_->windows.empty();
    }

    bool ToolResultHandoffs::blocks_dispatch() const
    {
        return impl_->failure.has_value() || !impl_->windows.empty() || !impl_->pending.empty();
    }

    std::size_t ToolResultHandoffs::pending_receipts() const
    {
        return impl_->pending.size();
    }

    std::expected<void, Error> ToolResultHandoffs::stop(std::chrono::milliseconds bound)
    {
        auto& s = *impl_;
        s.stopped = true;
        const auto deadline = Clock::now() + bound;
        std::optional<Error> first_error;
        while (!s.windows.empty())
        {
            auto it = s.windows.begin();
            if (auto released = s.release(it->second, deadline); !released && !first_error)
            {
                first_error = released.error();
            }
            // Stopping either way: an unreleased claim returns on its own
            // when its visibility timeout ends (never lost, never doubled).
            s.windows.erase(it);
            if (first_error)
            {
                s.windows.clear();
            }
        }
        if (first_error)
        {
            return std::unexpected(*first_error);
        }
        return {};
    }
} // namespace kaarne::Orchestrator
