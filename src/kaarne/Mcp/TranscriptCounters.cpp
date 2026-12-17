// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/TranscriptCounters.hpp"

#include "kaarne/Mcp/TranscriptParsing.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/TranscriptStore.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace kaarne::Mcp
{
    std::expected<CountersWindow, Error> read_counters_window(Storage::Database& db, const std::string& session_id)
    {
        auto current = Storage::get_agent_session(db, session_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return CountersWindow{}; // unknown session -- nothing to sync, not an error (same best-effort tier as the drain path itself)
        }

        CountersWindow window;
        window.session_found = true;
        window.cursor = (*current)->counters_synced_event_id;
        auto rows = Storage::read_transcript_events(db, session_id, window.cursor);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        window.rows = std::move(*rows);
        return window;
    }

    CountersDelta compute_counters_delta(std::int64_t cursor, const std::vector<Storage::TranscriptEventRow>& rows)
    {
        CountersDelta delta;
        delta.from_cursor = cursor;
        delta.next_cursor = cursor;
        if (rows.empty())
        {
            return delta; // nothing new since the last sync
        }

        auto parsed = parse_turns_from_window(rows);
        for (const auto& turn : parsed.turns)
        {
            if (turn.end_event_id != 0)
            {
                // Closed within this slice -- count it once, permanently:
                // the cursor advances past its own end_event_id, so no
                // future sync ever re-reads (or re-counts) these bytes.
                ++delta.turn_delta;
                delta.tool_call_delta += static_cast<std::int64_t>(turn.tool_calls.size());
                for (const auto& call : turn.tool_calls)
                {
                    // The tool name is known right here, so a write is told from a read
                    // at drain time. A writing call names every path it changed (a Codex fileChange lists them all);
                    // any other call (Read, ...) only its file_path, and never as written.
                    if (tool_writes_file(call.tool))
                    {
                        for (auto& path : tool_call_paths(call))
                        {
                            delta.new_file_paths.push_back(path);
                            delta.written_file_paths.push_back(std::move(path));
                        }
                    }
                    else if (!call.file_path.empty())
                    {
                        delta.new_file_paths.push_back(call.file_path);
                    }
                }
                delta.next_cursor = turn.end_event_id;
            }
            else
            {
                // A trailing, still-in-flight turn (only ever the LAST
                // entry in `parsed.turns` — flush_turn only force-flushes
                // an unclosed turn once, at the very end of the scan). Do
                // NOT count anything from it yet — rewind the cursor to
                // just before its own first line so the NEXT sync re-reads
                // it whole, once it either closes for real or grows
                // further. Not counting it here is what makes rewinding
                // safe: nothing about this turn has been double-booked.
                delta.next_cursor = turn.start_event_id > 0 ? turn.start_event_id - 1 : cursor;
            }
        }
        return delta;
    }

    std::expected<bool, Error> apply_counters_delta(Storage::Database& db, const std::string& session_id, const CountersDelta& delta)
    {
        // The compare half of the CAS. Runs in the same writer job as the
        // bump (single writer thread), so no other in-process bump can land
        // between this read and that write.
        auto current = Storage::get_agent_session(db, session_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value() || (*current)->counters_synced_event_id != delta.from_cursor)
        {
            return false;
        }
        auto bumped = Storage::bump_agent_session_counters(
            db, session_id, delta.turn_delta, delta.tool_call_delta, delta.new_file_paths, delta.next_cursor, delta.written_file_paths);
        if (!bumped)
        {
            return std::unexpected(bumped.error());
        }
        return true;
    }

    std::expected<void, Error> sync_agent_session_counters(
        Storage::Database& db, Storage::WriteQueue& write_queue, const std::string& session_id)
    {
        auto window = read_counters_window(db, session_id);
        if (!window)
        {
            return std::unexpected(window.error());
        }
        if (!window->session_found)
        {
            return {};
        }

        const CountersDelta delta = compute_counters_delta(window->cursor, window->rows);
        if (delta.empty())
        {
            return {}; // e.g. this slice was pure unparseable/mid-write fragment -- nothing to persist
        }

        auto applied = write_queue
                           .submit([&session_id, &delta](Storage::Database& writer_db) {
                               return apply_counters_delta(writer_db, session_id, delta);
                           })
                           .get();
        if (!applied)
        {
            return std::unexpected(applied.error());
        }
        return {}; // a refused CAS is fine: whichever sync moved the cursor counted these turns
    }

    namespace
    {
        // Keeps just enough trailing bytes to catch either marker split
        // across the boundary with the NEXT batch.
        constexpr std::size_t kProbeTailBytes = std::max(kTurnCloseMarker.size(), kKaarneTurnCloseMarker.size()) - 1;

        // An occurrence of `marker` in `scan` that ends past the first
        // `carried` bytes (the previous call's tail). An 8-byte "result"
        // occurrence that reaches the new bytes starts at most 7 bytes before
        // them, so this finds exactly the occurrences the old 7-byte tail
        // found: the wider tail never reports an old "result" twice.
        [[nodiscard]] bool has_new_marker(const std::string& scan, std::size_t carried, std::string_view marker)
        {
            for (auto at = scan.find(marker); at != std::string::npos; at = scan.find(marker, at + 1))
            {
                if (at + marker.size() > carried)
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] std::string tail_of(const std::vector<Storage::TranscriptEventRow>& rows)
        {
            std::string tail;
            for (auto it = rows.rbegin(); it != rows.rend() && tail.size() < kProbeTailBytes; ++it)
            {
                const std::size_t take = std::min(kProbeTailBytes - tail.size(), it->body.size());
                tail.insert(0, it->body, it->body.size() - take, take);
            }
            return tail;
        }

        // After a full sync: everything in `window` is accounted for.
        void reset_probe_to_window(CountersProbe& probe, const CountersWindow& window)
        {
            probe.primed = true;
            probe.probed_through = window.rows.empty() ? window.cursor : window.rows.back().event_id;
            probe.tail = tail_of(window.rows);
        }

        // Full catch-up: read (writer job) -> compute (here, unlocked) ->
        // CAS apply (writer job). On a refused CAS the probe is left
        // UNPRIMED so the next call re-syncs from the winner's cursor —
        // the winner may have read fewer rows than this window did.
        [[nodiscard]] std::expected<void, Error> full_sync_unlocked(
            Storage::WriteQueue& write_queue, const std::string& session_id, CountersProbe& probe)
        {
            probe.primed = false;
            auto window = write_queue
                              .submit([&session_id](Storage::Database& db) { return read_counters_window(db, session_id); })
                              .get();
            if (!window)
            {
                return std::unexpected(window.error());
            }
            if (!window->session_found)
            {
                return {}; // stays unprimed; cheap to re-check next call
            }

            const CountersDelta delta = compute_counters_delta(window->cursor, window->rows);
            if (!delta.empty())
            {
                auto applied = write_queue
                                   .submit([&session_id, &delta](Storage::Database& db) {
                                       return apply_counters_delta(db, session_id, delta);
                                   })
                                   .get();
                if (!applied)
                {
                    return std::unexpected(applied.error());
                }
                if (!*applied)
                {
                    return {}; // lost the race: unprimed, next call re-reads
                }
            }
            reset_probe_to_window(probe, *window);
            return {};
        }
    } // namespace

    bool probe_for_turn_close(CountersProbe& probe, const std::vector<Storage::TranscriptEventRow>& rows)
    {
        if (rows.empty())
        {
            return false;
        }
        const std::size_t carried = probe.tail.size();
        std::string scan = std::move(probe.tail);
        for (const auto& row : rows)
        {
            scan += row.body;
        }
        const bool found = has_new_marker(scan, carried, kTurnCloseMarker) || has_new_marker(scan, carried, kKaarneTurnCloseMarker);
        probe.tail = scan.size() > kProbeTailBytes ? scan.substr(scan.size() - kProbeTailBytes) : scan;
        probe.probed_through = rows.back().event_id;
        return found;
    }

    std::expected<void, Error> sync_agent_session_counters_unlocked(
        Storage::WriteQueue& write_queue, const std::string& session_id, CountersProbe& probe)
    {
        if (!probe.primed)
        {
            return full_sync_unlocked(write_queue, session_id, probe);
        }

        // Bounded read: only rows that landed since the last call.
        const std::int64_t since = probe.probed_through;
        auto fresh = write_queue
                         .submit([&session_id, since](Storage::Database& db) {
                             return Storage::read_transcript_events(db, session_id, since);
                         })
                         .get();
        if (!fresh)
        {
            return std::unexpected(fresh.error());
        }
        if (!probe_for_turn_close(probe, *fresh))
        {
            return {}; // no turn closed since last call -> counters cannot have changed
        }
        return full_sync_unlocked(write_queue, session_id, probe);
    }

    std::expected<void, Error> sync_agent_session_counters_via_queue(
        Storage::WriteQueue& write_queue, const std::string& session_id)
    {
        // full_sync_unlocked leaves the probe primed on success or on a
        // no-op window, unprimed on a refused CAS (or an unknown session).
        constexpr int kMaxCasAttempts = 4;
        for (int attempt = 0; attempt < kMaxCasAttempts; ++attempt)
        {
            CountersProbe probe;
            if (auto synced = full_sync_unlocked(write_queue, session_id, probe); !synced)
            {
                return synced;
            }
            if (probe.primed)
            {
                return {};
            }
        }
        return {};
    }
} // namespace kaarne::Mcp
