// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/UsageIngest.hpp"

#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/TranscriptEvents.hpp"

#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        namespace TE = TranscriptEvents;

        // How many distinct message ids the dedupe window remembers per
        // session. Parallel sub-agents interleave their lines, so a
        // single "last id" would re-count an id seen again after another
        // one; 32 comfortably covers any realistic interleave.
        constexpr std::size_t kDedupeWindow = 32;

        struct MessageUsage
        {
            std::string id;
            std::int64_t input = 0;
            std::int64_t cache_creation = 0;
            std::int64_t cache_read = 0;
            std::int64_t output = 0;
        };

        struct PendingUsage
        {
            std::int64_t turns = 0;
            std::int64_t input = 0;
            std::int64_t cache_creation = 0;
            std::int64_t cache_read = 0;
            std::int64_t output = 0;
            std::int64_t context = -1; // -1 = no main-thread message since the last flush (leave the column as is)

            [[nodiscard]] bool empty() const
            {
                return turns == 0 && input == 0 && cache_creation == 0 && cache_read == 0 && output == 0 && context < 0;
            }
        };

        struct SessionUsageState
        {
            std::string buf; // trailing partial line
            std::deque<MessageUsage> recent;
            PendingUsage pending;
            // Output tokens the assistant lines of the CURRENT turn have
            // contributed so far (the message_start snapshots); the turn's
            // `result` line reconciles them to the real total.
            std::int64_t turn_output = 0;
            std::int64_t last_flush_ms = 0;
        };

        std::mutex g_usage_mutex;
        std::unordered_map<std::string, SessionUsageState> g_usage_state;
        std::function<std::int64_t()> g_now_ms_override;

        [[nodiscard]] std::int64_t now_ms()
        {
            if (g_now_ms_override)
            {
                return g_now_ms_override();
            }
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        // One model call's usage (a Claude assistant line's message.usage, or
        // a harness-neutral event line's usage, decoded by Storage/TranscriptEvents) into
        // the session's pending deltas — see UsageIngest.hpp for the dedupe
        // and context rules.
        void account_usage(SessionUsageState& state, const TE::UsageCounts& usage)
        {
            MessageUsage seen{
                .id = usage.call_id,
                .input = usage.input_uncached,
                .cache_creation = usage.cache_write,
                .cache_read = usage.cache_read,
                .output = usage.output,
            };

            MessageUsage* counted = nullptr;
            if (!seen.id.empty())
            {
                for (auto& entry : state.recent)
                {
                    if (entry.id == seen.id)
                    {
                        counted = &entry;
                        break;
                    }
                }
            }

            if (counted != nullptr)
            {
                // A repeat of an id already counted: add only the growth.
                const auto grow = [](std::int64_t& have, std::int64_t now, std::int64_t& pending) {
                    if (now > have)
                    {
                        pending += now - have;
                        have = now;
                    }
                };
                grow(counted->input, seen.input, state.pending.input);
                grow(counted->cache_creation, seen.cache_creation, state.pending.cache_creation);
                grow(counted->cache_read, seen.cache_read, state.pending.cache_read);
                const auto before = state.pending.output;
                grow(counted->output, seen.output, state.pending.output);
                state.turn_output += state.pending.output - before;
            }
            else
            {
                ++state.pending.turns;
                state.pending.input += seen.input;
                state.pending.cache_creation += seen.cache_creation;
                state.pending.cache_read += seen.cache_read;
                state.pending.output += seen.output;
                state.turn_output += seen.output;
                state.recent.push_back(seen);
                if (state.recent.size() > kDedupeWindow)
                {
                    state.recent.pop_front();
                }
                counted = &state.recent.back();
            }

            if (usage.main_thread)
            {
                state.pending.context = counted->input + counted->cache_creation + counted->cache_read;
            }
        }

        // Root cause of a ~30x output undercount: the harness writes each assistant stream-json line when
        // its content block closes, i.e. BEFORE the API's final message_delta
        // carries the message's real output_tokens, so every assistant line
        // holds only the message_start snapshot (a few tokens). The honest
        // per-turn total arrives on the turn's `result` line
        // (`usage.output_tokens`, summed over every API call of that turn --
        // captured from a live claude: assistant snapshots 4+2 vs
        // result 160). Add the shortfall; never subtract (a result smaller
        // than what was counted keeps the larger, as input/cache already do).
        void reconcile_turn_output(SessionUsageState& state, std::int64_t total)
        {
            if (total > state.turn_output)
            {
                state.pending.output += total - state.turn_output;
            }
            state.turn_output = 0;
        }

        // Returns true when the line closes a turn: a Claude "type":"result",
        // a compact boundary, or a harness-neutral event line's turn_end that ends a turn.
        // Decoded by the shared reader
        // (Storage/TranscriptEvents); the accounting itself is unchanged.
        [[nodiscard]] bool process_line(SessionUsageState& state, const std::string& line)
        {
            // Cheap prefilter: a JSON-escaped occurrence inside a string
            // value always has a backslash before its closing quote, so
            // these literals only match real keys/values. A line with none
            // of them cannot carry usage, a boundary or a turn end.
            const bool maybe_usage = line.find("\"usage\"") != std::string::npos;
            const bool maybe_result = line.find("\"result\"") != std::string::npos;
            const bool maybe_compact = line.find("\"compact_boundary\"") != std::string::npos;
            const bool maybe_kaarne_event = line.find(TE::kKaarneEventMarker) != std::string::npos;
            if (!maybe_usage && !maybe_result && !maybe_compact && !maybe_kaarne_event)
            {
                return false;
            }
            bool closed = false;
            for (const auto& event : TE::decode_line(line).events)
            {
                if (event.kind == TE::Kind::usage)
                {
                    account_usage(state, event.usage);
                }
                else if (event.kind == TE::Kind::compact_boundary)
                {
                    // A compaction shrinks the
                    // live context NOW, but the next assistant line (the only
                    // other thing that sets `context`) may be many minutes
                    // away -- an idle session would keep reading as over its
                    // rotation threshold and be compacted again. The boundary's
                    // own post_tokens is the harness's honest post-compaction
                    // size; the boundary also closes the flush window like a
                    // result does, so the rotation pass sees it promptly.
                    if (event.compact.post_tokens >= 0)
                    {
                        state.pending.context = event.compact.post_tokens;
                    }
                    closed = true;
                }
                else if (event.kind == TE::Kind::turn_end && TE::turn_end_closes_turn(event))
                {
                    reconcile_turn_output(state, event.output_tokens_total);
                    closed = true;
                }
            }
            return closed;
        }

        [[nodiscard]] std::expected<void, Error> write_pending(Database& db, std::string_view session_id, const PendingUsage& pending)
        {
            auto update = Statement::create(
                db,
                "UPDATE agent_session SET usage_turns = usage_turns + ?1, usage_input_tokens = usage_input_tokens + ?2, "
                "usage_cache_creation_tokens = usage_cache_creation_tokens + ?3, "
                "usage_cache_read_tokens = usage_cache_read_tokens + ?4, usage_output_tokens = usage_output_tokens + ?5, "
                "usage_context_tokens = CASE WHEN ?6 >= 0 THEN ?6 ELSE usage_context_tokens END WHERE session_id = ?7");
            if (!update)
            {
                return std::unexpected(update.error());
            }
            const std::int64_t values[] = {pending.turns, pending.input, pending.cache_creation, pending.cache_read, pending.output, pending.context};
            for (int i = 0; i < 6; ++i)
            {
                if (auto r = update->bind(i + 1, values[i]); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (auto r = update->bind(7, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // Caller holds g_usage_mutex. On failure the pending deltas stay
        // for the next attempt.
        [[nodiscard]] std::expected<void, Error> flush_locked(Database& db, std::string_view session_id, SessionUsageState& state)
        {
            state.last_flush_ms = now_ms();
            if (state.pending.empty())
            {
                return {};
            }
            if (auto written = write_pending(db, session_id, state.pending); !written)
            {
                return written;
            }
            state.pending = PendingUsage{};
            return {};
        }
    } // namespace

    void ingest_usage_events(Database& db, std::string_view session_id, std::string_view body)
    {
        if (session_id.empty() || body.empty())
        {
            return;
        }
        const std::string key(session_id);

        std::lock_guard<std::mutex> lock(g_usage_mutex);
        auto [it, inserted] = g_usage_state.try_emplace(key);
        SessionUsageState& state = it->second;
        if (inserted)
        {
            state.last_flush_ms = now_ms(); // the interval runs from the first chunk seen, not from zero
        }

        state.buf.append(body);
        bool turn_closed = false;
        std::size_t pos = 0;
        while (true)
        {
            const auto newline = state.buf.find('\n', pos);
            if (newline == std::string::npos)
            {
                break;
            }
            const std::string line = state.buf.substr(pos, newline - pos);
            pos = newline + 1;
            if (!line.empty() && process_line(state, line))
            {
                turn_closed = true;
            }
        }
        state.buf.erase(0, pos);

        if (state.pending.empty())
        {
            return;
        }
        if (turn_closed || now_ms() - state.last_flush_ms >= kUsageFlushIntervalMs)
        {
            (void)flush_locked(db, session_id, state); // best effort: a failure keeps the deltas pending
        }
    }

    std::expected<void, Error> flush_session_usage(Database& db, std::string_view session_id, bool forget)
    {
        std::lock_guard<std::mutex> lock(g_usage_mutex);
        auto it = g_usage_state.find(std::string(session_id));
        if (it == g_usage_state.end())
        {
            return {};
        }
        if (auto flushed = flush_locked(db, session_id, it->second); !flushed)
        {
            return flushed;
        }
        if (forget)
        {
            g_usage_state.erase(it);
        }
        return {};
    }

    void set_usage_clock_for_testing(std::function<std::int64_t()> now_ms_fn)
    {
        std::lock_guard<std::mutex> lock(g_usage_mutex);
        g_now_ms_override = std::move(now_ms_fn);
    }

    void reset_usage_ingest_for_testing()
    {
        std::lock_guard<std::mutex> lock(g_usage_mutex);
        g_usage_state.clear();
    }
} // namespace kaarne::Storage
