// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The liveness signals the freeze-trap thread
// (Mcp/FreezeTrap.hpp) reads. Every member here is a plain atomic: the
// trap NEVER takes a lock to read any of it, and the publishers never take
// a lock to write it. Lives at src/kaarne/ (header-only, constant-initialised
// inline globals) because its publishers span every layer:
// LogPath.cpp (kaarne_discovery), Storage::ActivityMarker (kaarne_storage),
// HttpServer.cpp/Server.cpp (kaarne_mcp) and main.cpp's heartbeat.
//
// Why this exists, when Server::run_hang_watchdog already does: during the
// a real freeze that watchdog wrote nothing at all, and
// the lock-free heartbeat thread went silent too. The watchdog logs through
// the shared logger before it dumps, builds std::strings, and reads
// ActivityMarker under that marker's own mutex. The trap must still work
// when the logger, the heap or any Kaarne mutex is the stuck thing.

#include "kaarne/Platform/FreezeDump.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>

namespace kaarne::FreezeSignals
{
    [[nodiscard]] inline std::uint64_t steady_now_ns() noexcept
    {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    [[nodiscard]] inline std::uint64_t wall_now_ms() noexcept
    {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    }

    namespace detail
    {
        // Packs up to N*8 bytes into N relaxed atomic words. All accesses go
        // through atomics, so a concurrent reader is a race only on values,
        // never undefined behaviour. The seq counter around each copy tells
        // the reader whether what it got is consistent.
        template <std::size_t N>
        inline void store_words(std::atomic<std::uint64_t> (&words)[N], std::string_view text) noexcept
        {
            const std::size_t n = (std::min)(text.size(), N * 8);
            for (std::size_t w = 0; w * 8 < n; ++w)
            {
                std::uint64_t value = 0;
                const std::size_t chunk = (std::min)(std::size_t{8}, n - w * 8);
                std::memcpy(&value, text.data() + w * 8, chunk);
                words[w].store(value, std::memory_order_relaxed);
            }
        }

        template <std::size_t N>
        inline void load_words(const std::atomic<std::uint64_t> (&words)[N], char* out, std::size_t len) noexcept
        {
            const std::size_t n = (std::min)(len, N * 8);
            for (std::size_t w = 0; w * 8 < n; ++w)
            {
                const std::uint64_t value = words[w].load(std::memory_order_relaxed);
                const std::size_t chunk = (std::min)(std::size_t{8}, n - w * 8);
                std::memcpy(out + w * 8, &value, chunk);
            }
        }
    } // namespace detail

    // "Who holds it, since when, on which OS thread." One writer at a time:
    // the only production publisher is Storage::ActivityMarker::begin/end,
    // which already serialises its own calls under its own mutex. A
    // seqlock (seq odd = writing) lets a reader detect a torn copy and
    // retry, so it never reports half of one label and half of another.
    class HolderSlot
    {
    public:
        static constexpr std::size_t kLabelWords = 16;
        static constexpr std::size_t kLabelBytes = kLabelWords * 8;

        struct Snapshot
        {
            bool held = false;
            std::uint64_t since_steady_ns = 0;
            std::uint64_t since_wall_ms = 0;
            std::uint64_t last_release_steady_ns = 0;
            std::uint64_t acquisitions = 0;
            std::uint32_t os_tid = 0;
            std::uint32_t label_len = 0;
            char label[kLabelBytes + 1] = {};
        };

        constexpr HolderSlot() noexcept = default;
        HolderSlot(const HolderSlot&) = delete;
        HolderSlot& operator=(const HolderSlot&) = delete;

        void publish(std::string_view label) noexcept
        {
            publish_at(label, steady_now_ns(), wall_now_ms(), Platform::current_os_thread_id());
        }

        void publish_at(std::string_view label, std::uint64_t steady_ns, std::uint64_t wall_ms, std::uint32_t tid) noexcept
        {
            const std::uint64_t s = seq_.load(std::memory_order_relaxed);
            seq_.store(s + 1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            const std::size_t len = (std::min)(label.size(), kLabelBytes);
            detail::store_words(words_, label.substr(0, len));
            len_.store(static_cast<std::uint32_t>(len), std::memory_order_relaxed);
            tid_.store(tid, std::memory_order_relaxed);
            since_wall_ms_.store(wall_ms, std::memory_order_relaxed);
            since_steady_ns_.store(steady_ns == 0 ? 1 : steady_ns, std::memory_order_relaxed);
            acquisitions_.store(acquisitions_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            seq_.store(s + 2, std::memory_order_release);
        }

        void clear() noexcept
        {
            clear_at(steady_now_ns());
        }

        void clear_at(std::uint64_t steady_ns) noexcept
        {
            const std::uint64_t s = seq_.load(std::memory_order_relaxed);
            seq_.store(s + 1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            since_steady_ns_.store(0, std::memory_order_relaxed);
            last_release_ns_.store(steady_ns, std::memory_order_relaxed);
            seq_.store(s + 2, std::memory_order_release);
        }

        // False when every attempt overlapped a write (the slot is changing
        // extremely fast). `out` is then left with the last attempt's
        // values and must not be trusted.
        bool read(Snapshot& out) const noexcept
        {
            for (int attempt = 0; attempt < 64; ++attempt)
            {
                const std::uint64_t s1 = seq_.load(std::memory_order_acquire);
                if ((s1 & 1U) != 0)
                {
                    continue;
                }
                const std::uint64_t since = since_steady_ns_.load(std::memory_order_relaxed);
                out.held = since != 0;
                out.since_steady_ns = since;
                out.since_wall_ms = since_wall_ms_.load(std::memory_order_relaxed);
                out.last_release_steady_ns = last_release_ns_.load(std::memory_order_relaxed);
                out.acquisitions = acquisitions_.load(std::memory_order_relaxed);
                out.os_tid = tid_.load(std::memory_order_relaxed);
                const std::uint32_t len = (std::min)(len_.load(std::memory_order_relaxed), static_cast<std::uint32_t>(kLabelBytes));
                detail::load_words(words_, out.label, len);
                out.label[len] = '\0';
                out.label_len = len;
                std::atomic_thread_fence(std::memory_order_acquire);
                if (seq_.load(std::memory_order_relaxed) == s1)
                {
                    return true;
                }
            }
            return false;
        }

    private:
        std::atomic<std::uint64_t> seq_{0};
        std::atomic<std::uint64_t> since_steady_ns_{0}; // 0 = not held
        std::atomic<std::uint64_t> since_wall_ms_{0};
        std::atomic<std::uint64_t> last_release_ns_{0};
        std::atomic<std::uint64_t> acquisitions_{0};
        std::atomic<std::uint32_t> tid_{0};
        std::atomic<std::uint32_t> len_{0};
        std::atomic<std::uint64_t> words_[kLabelWords]{};
    };

    // Plain tick timestamps (steady ns; 0 = never ticked).
    struct Ticks
    {
        std::atomic<std::uint64_t> heartbeat_ns{0};
        std::atomic<std::uint64_t> heartbeat_interval_ms{0};
        std::atomic<std::uint64_t> http_start_ns{0};
        std::atomic<std::uint64_t> http_done_ns{0};
        std::atomic<std::uint64_t> http_requests{0};
        std::atomic<std::int64_t> http_in_flight{0};
        std::atomic<std::uint64_t> hang_watchdog_ns{0};   // Server::run_hang_watchdog, once per sample
        std::atomic<std::uint64_t> transcript_drain_ns{0}; // Server's background transcript drain, once per pass
    };

    // kaarne::append_server_log_line's own I/O (root resolution,
    // CreateFile, WriteFile, CloseHandle), as counters: how many appends
    // are inside it right now, since when the count has been non-zero,
    // and when the last one started/ended. A stall = appends in flight and
    // none finished for a long time.
    struct LogAppend
    {
        std::atomic<std::int64_t> in_flight{0};
        std::atomic<std::uint64_t> in_flight_since_ns{0}; // 0 when nothing is in flight
        std::atomic<std::uint64_t> last_start_ns{0};
        std::atomic<std::uint64_t> last_end_ns{0};
        std::atomic<std::uint64_t> completed{0};

        void begin() noexcept
        {
            const std::uint64_t now = steady_now_ns();
            last_start_ns.store(now, std::memory_order_relaxed);
            if (in_flight.fetch_add(1, std::memory_order_acq_rel) == 0)
            {
                in_flight_since_ns.store(now, std::memory_order_release);
            }
        }

        void end() noexcept
        {
            last_end_ns.store(steady_now_ns(), std::memory_order_release);
            completed.fetch_add(1, std::memory_order_relaxed);
            if (in_flight.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                in_flight_since_ns.store(0, std::memory_order_release);
            }
        }

        // How long appends have been in flight with none finishing (0 = not
        // stalled). Racy by design (relaxed reads), only ever an estimate.
        [[nodiscard]] std::uint64_t stall_ns(std::uint64_t now_ns) const noexcept
        {
            if (in_flight.load(std::memory_order_acquire) <= 0)
            {
                return 0;
            }
            const std::uint64_t since = in_flight_since_ns.load(std::memory_order_acquire);
            const std::uint64_t ended = last_end_ns.load(std::memory_order_acquire);
            const std::uint64_t from = since > ended ? since : ended;
            return from == 0 || now_ns <= from ? 0 : now_ns - from;
        }
    };

    // The last 256 lines handed to kaarne::append_server_log_line, each
    // marked pending until its write returned. A line that stays pending
    // names the thread (and the moment) stuck in the log write. Writers
    // claim a slot with one CAS. A busy slot or a newer claim means the
    // line is DROPPED (counted), never waited for.
    class LogRing
    {
    public:
        static constexpr std::size_t kSlots = 256;
        static constexpr std::size_t kTextWords = 27;
        static constexpr std::size_t kTextBytes = kTextWords * 8; // 216

        enum State : std::uint32_t
        {
            kPending = 0,
            kWritten = 1,
            kFailed = 2,
        };

        struct Entry
        {
            std::uint64_t index = 0;
            std::uint64_t wall_ms = 0;
            std::uint64_t steady_ns = 0;
            std::uint32_t os_tid = 0;
            std::uint32_t state = kPending;
            std::uint32_t len = 0;
            std::uint32_t full_len = 0;
            char text[kTextBytes + 1] = {};
        };

        constexpr LogRing() noexcept = default;
        LogRing(const LogRing&) = delete;
        LogRing& operator=(const LogRing&) = delete;

        // Returns a token for mark() (0 = the line was dropped).
        std::uint64_t append(std::string_view line) noexcept
        {
            return append_at(line, steady_now_ns(), wall_now_ms(), Platform::current_os_thread_id());
        }

        std::uint64_t append_at(std::string_view line, std::uint64_t steady_ns, std::uint64_t wall_ms, std::uint32_t tid) noexcept
        {
            const std::uint64_t index = next_.fetch_add(1, std::memory_order_relaxed);
            Slot& slot = slots_[index % kSlots];
            const std::uint64_t claimed = 2 * index + 1;
            std::uint64_t current = slot.seq.load(std::memory_order_relaxed);
            do
            {
                if ((current & 1U) != 0 || current > claimed)
                {
                    dropped_.fetch_add(1, std::memory_order_relaxed);
                    return 0;
                }
            } while (!slot.seq.compare_exchange_weak(current, claimed, std::memory_order_relaxed, std::memory_order_relaxed));
            std::atomic_thread_fence(std::memory_order_release);
            const std::size_t len = (std::min)(line.size(), kTextBytes);
            detail::store_words(slot.words, line.substr(0, len));
            slot.len.store(static_cast<std::uint32_t>(len), std::memory_order_relaxed);
            slot.full_len.store(static_cast<std::uint32_t>((std::min)(line.size(), std::size_t{0xFFFFFFFFU})), std::memory_order_relaxed);
            slot.tid.store(tid, std::memory_order_relaxed);
            slot.wall_ms.store(wall_ms, std::memory_order_relaxed);
            slot.steady_ns.store(steady_ns, std::memory_order_relaxed);
            slot.state.store((index << 2) | kPending, std::memory_order_relaxed);
            slot.seq.store(2 * index + 2, std::memory_order_release);
            return index + 1;
        }

        // Pending -> written/failed, only if the slot still holds that
        // same line (a CAS on index+state, so a stale mark can never
        // overwrite a newer line's state).
        void mark(std::uint64_t token, State state) noexcept
        {
            if (token == 0)
            {
                return;
            }
            const std::uint64_t index = token - 1;
            Slot& slot = slots_[index % kSlots];
            std::uint64_t expected = (index << 2) | kPending;
            slot.state.compare_exchange_strong(expected, (index << 2) | state, std::memory_order_release, std::memory_order_relaxed);
        }

        [[nodiscard]] std::uint64_t next_index() const noexcept
        {
            return next_.load(std::memory_order_acquire);
        }

        [[nodiscard]] std::uint64_t dropped() const noexcept
        {
            return dropped_.load(std::memory_order_relaxed);
        }

        // False when `index` is not (or no longer, or not yet completely)
        // in the ring.
        bool read(std::uint64_t index, Entry& out) const noexcept
        {
            const Slot& slot = slots_[index % kSlots];
            const std::uint64_t expected = 2 * index + 2;
            const std::uint64_t s1 = slot.seq.load(std::memory_order_acquire);
            if (s1 != expected)
            {
                return false;
            }
            out.index = index;
            out.wall_ms = slot.wall_ms.load(std::memory_order_relaxed);
            out.steady_ns = slot.steady_ns.load(std::memory_order_relaxed);
            out.os_tid = slot.tid.load(std::memory_order_relaxed);
            const std::uint64_t state_word = slot.state.load(std::memory_order_acquire);
            out.state = static_cast<std::uint32_t>(state_word & 3U);
            out.full_len = slot.full_len.load(std::memory_order_relaxed);
            const std::uint32_t len = (std::min)(slot.len.load(std::memory_order_relaxed), static_cast<std::uint32_t>(kTextBytes));
            detail::load_words(slot.words, out.text, len);
            out.text[len] = '\0';
            out.len = len;
            std::atomic_thread_fence(std::memory_order_acquire);
            return slot.seq.load(std::memory_order_relaxed) == s1 && (state_word >> 2) == index;
        }

    private:
        struct Slot
        {
            std::atomic<std::uint64_t> seq{0}; // 0 empty, odd = being written, 2*index+2 = committed
            std::atomic<std::uint64_t> wall_ms{0};
            std::atomic<std::uint64_t> steady_ns{0};
            std::atomic<std::uint64_t> state{0}; // (index << 2) | State
            std::atomic<std::uint32_t> tid{0};
            std::atomic<std::uint32_t> len{0};
            std::atomic<std::uint32_t> full_len{0};
            std::atomic<std::uint64_t> words[kTextWords]{};
        };

        std::atomic<std::uint64_t> next_{0};
        std::atomic<std::uint64_t> dropped_{0};
        Slot slots_[kSlots]{};
    };

    // Every signal in ONE standard-layout block of fixed-size atomics (no
    // pointers, no std::string), so a later out-of-process watcher can map
    // it from a file unchanged (Chief addendum; that watcher is NOT part of
    // this task). Publishers address a holder slot by index, never by
    // pointer.
    enum HolderIndex : int
    {
        kDispatchHolder = 0,
        kWriterHolder = 1,
        kHolderCount = 2,
    };

    struct Block
    {
        std::uint64_t magic = 0x5041525445455246ULL; // "FREETRAP" (little-endian bytes), for a future mapped-file reader
        std::uint32_t version = 1;
        std::uint32_t reserved = 0;
        HolderSlot holders[kHolderCount]{};
        Ticks ticks{};
        LogAppend log_append{};
        LogRing ring{};
    };

    static_assert(std::is_standard_layout_v<Block>);
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    static_assert(std::atomic<std::int64_t>::is_always_lock_free);
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free);

    // The process-wide block. Constant-initialised (no dynamic init, no
    // first-use guard lock), usable from any thread at any point of the
    // process lifetime.
    inline constinit Block g_block{};

    [[nodiscard]] inline Block& block() noexcept
    {
        return g_block;
    }

    [[nodiscard]] inline HolderSlot& dispatch_slot() noexcept
    {
        return g_block.holders[kDispatchHolder];
    }

    [[nodiscard]] inline HolderSlot& writer_slot() noexcept
    {
        return g_block.holders[kWriterHolder];
    }

    [[nodiscard]] inline HolderSlot* holder_slot(int index) noexcept
    {
        return index >= 0 && index < kHolderCount ? &g_block.holders[index] : nullptr;
    }

    [[nodiscard]] inline Ticks& ticks() noexcept
    {
        return g_block.ticks;
    }

    [[nodiscard]] inline LogAppend& log_append() noexcept
    {
        return g_block.log_append;
    }

    [[nodiscard]] inline LogRing& log_ring() noexcept
    {
        return g_block.ring;
    }

    // THE one probe kaarne::append_server_log_line instantiates: it records
    // the line in the ring (pending) and counts the append as in flight;
    // written() marks it done, and a probe destroyed without written() (the
    // exception path) marks it failed. Kept as one guard so the planned
    // async logger can move it onto its
    // logger thread unchanged.
    class LogAppendProbe
    {
    public:
        explicit LogAppendProbe(std::string_view line) noexcept : token_(g_block.ring.append(line))
        {
            g_block.log_append.begin();
        }
        LogAppendProbe(const LogAppendProbe&) = delete;
        LogAppendProbe& operator=(const LogAppendProbe&) = delete;
        ~LogAppendProbe()
        {
            finish(LogRing::kFailed);
        }

        void written() noexcept
        {
            finish(LogRing::kWritten);
        }

        // The ring token (index + 1; 0 = the line was dropped from the ring).
        [[nodiscard]] std::uint64_t token() const noexcept
        {
            return token_;
        }

    private:
        void finish(LogRing::State state) noexcept
        {
            if (!finished_)
            {
                finished_ = true;
                g_block.log_append.end();
                g_block.ring.mark(token_, state);
            }
        }

        std::uint64_t token_;
        bool finished_ = false;
    };

    inline void heartbeat_tick(std::uint64_t interval_ms) noexcept
    {
        g_block.ticks.heartbeat_interval_ms.store(interval_ms, std::memory_order_relaxed);
        g_block.ticks.heartbeat_ns.store(steady_now_ns(), std::memory_order_release);
    }

    inline void hang_watchdog_tick() noexcept
    {
        g_block.ticks.hang_watchdog_ns.store(steady_now_ns(), std::memory_order_relaxed);
    }

    inline void transcript_drain_tick() noexcept
    {
        g_block.ticks.transcript_drain_ns.store(steady_now_ns(), std::memory_order_relaxed);
    }

    inline void http_request_started() noexcept
    {
        g_block.ticks.http_in_flight.fetch_add(1, std::memory_order_relaxed);
        g_block.ticks.http_requests.fetch_add(1, std::memory_order_relaxed);
        g_block.ticks.http_start_ns.store(steady_now_ns(), std::memory_order_relaxed);
    }

    inline void http_request_done() noexcept
    {
        g_block.ticks.http_in_flight.fetch_sub(1, std::memory_order_relaxed);
        g_block.ticks.http_done_ns.store(steady_now_ns(), std::memory_order_relaxed);
    }
} // namespace kaarne::FreezeSignals
