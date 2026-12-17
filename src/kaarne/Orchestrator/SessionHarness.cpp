// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/SessionHarness.hpp"

#include "kaarne/LogPath.hpp" // The api-error server.log line
#include "kaarne/Orchestrator/ClaudeHarness.hpp"
#include "kaarne/Storage/TranscriptEvents.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>
#include <unordered_map>

namespace kaarne::Orchestrator
{
    std::optional<std::expected<InterruptOutcome, Error>> interrupt_outcome_for(InterruptAcknowledgement acknowledgement)
    {
        switch (acknowledgement)
        {
        case InterruptAcknowledgement::Acknowledged:
            return std::expected<InterruptOutcome, Error>(InterruptOutcome{.mechanism = InterruptMechanism::ControlRequest});
        case InterruptAcknowledgement::Rejected:
            // The harness received and understood the request and said no:
            // reported honestly, never retried through the console helper.
            return std::expected<InterruptOutcome, Error>(std::unexpected(
                Error{.code = 0, .message = "AgentProcess::interrupt: control_request returned a non-success control_response"}));
        case InterruptAcknowledgement::Unknown:
            break;
        }
        return std::nullopt;
    }

    InterruptAcknowledgement await_interrupt_acknowledgement(HarnessInterrupt& request, std::chrono::milliseconds bound)
    {
        if (!request.acknowledgement.valid())
        {
            return InterruptAcknowledgement::Unknown;
        }
        if (request.acknowledgement.wait_for(bound) != std::future_status::ready)
        {
            return InterruptAcknowledgement::Unknown;
        }
        try
        {
            return request.acknowledgement.get();
        }
        catch (const std::future_error&)
        {
            return InterruptAcknowledgement::Unknown; // broken promise: the adapter dropped the request
        }
    }

    namespace
    {
        // The turn-end detector FollowUpQueue::note_output used to run
        // itself, moved here unchanged (the queue's own copy is deleted): a line carrying
        // `"type":"result"` ends a Claude stream-json turn. A generous cap
        // on the unscanned tail kept between chunks -- only the tail can
        // hold a marker split across two reads (session_harness_test pins
        // the chunk-for-chunk parity).
        constexpr std::size_t kMaxBufferedBytes = 65536;
        constexpr std::size_t kTrimTailBytes = 8192;
        constexpr std::size_t kMaxLineBytes = 262144; // A stdout line longer than this is not scanned for an API error
        // The shared reader's constant. This
        // reads the live Claude child's stdout, which is always Claude
        // stream-json (Codex counts turns from its protocol events, see
        // CodexSessionHarness::observe_output), so the byte rule is unchanged.
        constexpr std::string_view kTurnEndMarker = Storage::TranscriptEvents::kClaudeResultTypeMarker;

        class ClaudeSessionHarness final : public SessionHarness
        {
        public:
            bool ready_on_start() const override { return true; }

            // Claude keeps
            // storing today's stream-json line, so the wire form IS the
            // stored form -- byte for byte, trailing newline included.
            std::string store_message(std::string_view text, const std::vector<UserImageAttachment>& images) override
            {
                return encode_stream_json_user_message(text, images);
            }

            // Legacy (and current Claude) bodies pass through byte-exact,
            // including opaque non-JSON lines the old registry accepted. A
            // neutral envelope (a row a Codex-era daemon or a future Claude
            // flip wrote) is read and encoded as the same stream-json line;
            // an unknown version or malformed envelope fails closed -- the
            // delivery fails and the row is retained, never written raw.
            std::expected<std::string, Error> encode_message(std::string_view stored) override
            {
                if (!is_user_message_envelope(stored))
                {
                    return std::string(stored);
                }
                auto message = read_user_message(stored);
                if (!message)
                {
                    return std::unexpected(message.error());
                }
                return encode_stream_json_user_message(message->text, message->images);
            }

            std::size_t observe_output(std::string_view chunk) override
            {
                const std::lock_guard<std::mutex> lock(output_mutex_);
                output_tail_.append(chunk);
                if (output_tail_.size() > kMaxBufferedBytes)
                {
                    output_tail_.erase(0, output_tail_.size() - kTrimTailBytes);
                }
                note_api_error_lines_locked(chunk);
                if (output_tail_.find(kTurnEndMarker) == std::string::npos)
                {
                    return 0;
                }
                output_tail_.clear();
                return std::numeric_limits<std::size_t>::max();
            }

            std::expected<HarnessInterrupt, Error> begin_interrupt() override
            {
                // Unique per daemon process: a local correlation token for
                // one child's own stdin/stdout round trip, never persisted.
                static std::atomic<std::uint64_t> next_id{0};
                std::string id = "kaarne-interrupt-" + std::to_string(next_id.fetch_add(1, std::memory_order_relaxed));
                std::promise<InterruptAcknowledgement> reply;
                HarnessInterrupt request{.id = id, .wire = encode_control_request_interrupt(id), .acknowledgement = reply.get_future()};
                const std::lock_guard<std::mutex> lock(control_mutex_);
                pending_.emplace(std::move(id), std::move(reply));
                return request;
            }

            void abandon_interrupt(std::string_view id) override
            {
                const std::lock_guard<std::mutex> lock(control_mutex_);
                pending_.erase(std::string(id));
            }

            void observe_control_output(std::string_view chunk) override
            {
                const std::lock_guard<std::mutex> lock(control_mutex_);
                while (!chunk.empty())
                {
                    const auto newline = chunk.find('\n');
                    const auto part = chunk.substr(0, newline);
                    if (!discard_control_line_)
                    {
                        if (part.size() > kClaudeMaxControlLineBytes - control_line_.size())
                        {
                            // Over the cap: drop what we have and everything
                            // up to the next newline, then resynchronise.
                            control_line_.clear();
                            control_line_.shrink_to_fit();
                            discard_control_line_ = true;
                        }
                        else
                        {
                            control_line_.append(part);
                        }
                    }
                    if (newline == std::string_view::npos)
                    {
                        break;
                    }
                    if (!discard_control_line_)
                    {
                        consume_control_line_locked();
                    }
                    control_line_.clear();
                    discard_control_line_ = false;
                    chunk.remove_prefix(newline + 1);
                }
            }

        private:
            // The turn-end line is an API error -> one server.log
            // line (nothing was logged before). Lines are re-assembled from the chunks here, apart from the
            // turn-end tail scan above, which stays byte-for-byte what it was. api_retry lines of the turn give the
            // `harnessRetries=N/M` the CLI had used when it gave up. The CLI's session_id is the only session
            // identity this adapter has (the factory takes none), so `session=` is that id, the row's
            // externalSessionId. Called with output_mutex_ held; the line prefilters keep the common chunk free of JSON parsing.
            void note_api_error_lines_locked(std::string_view chunk)
            {
                line_buffer_.append(chunk);
                std::size_t start = 0;
                for (auto newline = line_buffer_.find('\n'); newline != std::string::npos; newline = line_buffer_.find('\n', start))
                {
                    const std::string_view line(line_buffer_.data() + start, newline - start);
                    start = newline + 1;
                    if (line.size() > kMaxLineBytes)
                    {
                        continue;
                    }
                    if (line.find("\"api_retry\"") != std::string_view::npos)
                    {
                        if (const auto retry = Storage::TranscriptEvents::api_retry_of(line))
                        {
                            retry_attempt_ = retry->attempt;
                            retry_max_ = retry->max_retries;
                        }
                    }
                    else if (line.find(kTurnEndMarker) != std::string_view::npos)
                    {
                        if (const auto error = Storage::TranscriptEvents::api_error_of(line))
                        {
                            log_api_error(line, *error);
                        }
                        retry_attempt_ = 0;
                        retry_max_ = 0;
                    }
                }
                line_buffer_.erase(0, start);
                if (line_buffer_.size() > kMaxLineBytes)
                {
                    // An over-long partial line: drop it; the next newline resynchronises (its tail is then
                    // skipped by the size guard above, or reads as garbage no prefilter accepts).
                    line_buffer_.clear();
                }
            }

            void log_api_error(std::string_view line, const Storage::TranscriptEvents::ApiError& error) const
            {
                std::string session = "-";
                const auto parsed = nlohmann::json::parse(line, nullptr, false);
                if (parsed.is_object() && parsed.contains("session_id") && parsed.at("session_id").is_string())
                {
                    session = parsed.at("session_id").get<std::string>();
                }
                kaarne::append_server_log_line("api-error session=" + session +
                    " class=" + std::string(Storage::TranscriptEvents::api_error_class_name(error.cls)) +
                    " status=" + std::to_string(error.status) + " harnessRetries=" + std::to_string(retry_attempt_) + "/" +
                    std::to_string(retry_max_));
            }

            // Only a structured control_response for an OUTSTANDING request
            // id acknowledges; unknown, late or abandoned ids create no state.
            void consume_control_line_locked()
            {
                if (pending_.empty())
                {
                    return;
                }
                const auto response = parse_claude_control_response(control_line_);
                if (!response)
                {
                    return;
                }
                const auto found = pending_.find(response->request_id);
                if (found == pending_.end())
                {
                    return;
                }
                found->second.set_value(response->success() ? InterruptAcknowledgement::Acknowledged : InterruptAcknowledgement::Rejected);
                pending_.erase(found);
            }

            std::mutex output_mutex_; // guards output_tail_, line_buffer_ and retry_* only
            std::string output_tail_;
            std::string line_buffer_;            // The unfinished stdout line(s), at most kMaxLineBytes
            std::int64_t retry_attempt_ = 0;     // Newest api_retry of the current turn
            std::int64_t retry_max_ = 0;

            std::mutex control_mutex_; // guards control_line_/discard_control_line_/pending_; a leaf lock
            std::string control_line_;
            bool discard_control_line_ = false;
            std::unordered_map<std::string, std::promise<InterruptAcknowledgement>> pending_;
        };
    } // namespace

    std::shared_ptr<SessionHarness> make_claude_session_harness()
    {
        return std::make_shared<ClaudeSessionHarness>();
    }
} // namespace kaarne::Orchestrator
