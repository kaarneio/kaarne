// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/FreezeTrap.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Storage/LockTrace.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <system_error>

namespace kaarne::Mcp::FreezeTrap
{
    // ---- the pure detector -------------------------------------------------------------------------

    long long heartbeat_limit_ms(long long interval_ms) noexcept
    {
        return (std::max)(kHeartbeatStaleMs, interval_ms + kHeartbeatSlackMs);
    }

    unsigned evaluate_triggers(const Sample& s) noexcept
    {
        unsigned triggers = kTriggerNone;
        if (s.dispatch_held && s.now_ms - s.dispatch_since_ms > kDispatchHeldThresholdMs)
        {
            triggers |= kTriggerDispatchHeld;
        }
        if (s.heartbeat_seen && s.now_ms - s.heartbeat_last_ms > heartbeat_limit_ms(s.heartbeat_interval_ms))
        {
            triggers |= kTriggerHeartbeatStale;
        }
        if (s.writer_busy && s.now_ms - s.writer_since_ms > kWriterStalledMs)
        {
            triggers |= kTriggerWriterStalled;
        }
        if (s.log_pending && s.now_ms - s.log_pending_since_ms > kLogPendingMs)
        {
            triggers |= kTriggerLogPending;
        }
        return triggers;
    }

    Decision Detector::step(const Sample& sample) noexcept
    {
        Decision d;
        d.triggers = evaluate_triggers(sample);
        if (d.triggers == kTriggerNone)
        {
            if (stuck_)
            {
                d.cleared = true;
                d.episode_start_ms = episode_start_ms_;
                d.episode_ms = sample.now_ms - episode_start_ms_;
                d.episode_dumps = dumps_;
                stuck_ = false;
                dumps_ = 0;
                episode_start_ms_ = 0;
                last_dump_ms_ = 0;
            }
            return d;
        }
        if (!stuck_)
        {
            stuck_ = true;
            episode_start_ms_ = sample.now_ms;
            dumps_ = 0;
        }
        d.episode_start_ms = episode_start_ms_;
        d.episode_ms = sample.now_ms - episode_start_ms_;
        const bool due = dumps_ == 0 || (dumps_ < kMaxTextDumpsPerEpisode && sample.now_ms - last_dump_ms_ >= kRepeatIntervalMs);
        if (due)
        {
            ++dumps_;
            last_dump_ms_ = sample.now_ms;
            d.dump = true;
            d.dump_number = dumps_;
            if (dumps_ == 1 && minidumps_ < kMaxMinidumpsPerProcess)
            {
                d.minidump = true;
                ++minidumps_;
            }
        }
        d.episode_dumps = dumps_;
        return d;
    }

    // ---- the live trap -----------------------------------------------------------------------------

    Sources Sources::process() noexcept
    {
        return Sources{&FreezeSignals::block()};
    }

    namespace
    {
        constexpr std::size_t kTextCapacity = std::size_t{1} << 20;
        constexpr std::uintmax_t kRotateBytes = 32ULL * 1024 * 1024;

        [[nodiscard]] long long ns_to_ms(std::uint64_t ns) noexcept
        {
            return static_cast<long long>(ns / 1000000ULL);
        }

        // Days since 1970-01-01 -> civil date (H. Hinnant's algorithm): no
        // CRT time function (some of those lock), pure arithmetic.
        void civil_from_days(long long z, long long& y, unsigned& m, unsigned& d) noexcept
        {
            z += 719468;
            const long long era = (z >= 0 ? z : z - 146096) / 146097;
            const auto doe = static_cast<unsigned>(z - era * 146097);
            const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
            y = static_cast<long long>(yoe) + era * 400;
            const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
            const unsigned mp = (5 * doy + 2) / 153;
            d = doy - (153 * mp + 2) / 5 + 1;
            m = mp < 10 ? mp + 3 : mp - 9;
            y += (m <= 2) ? 1 : 0;
        }

        const char* trigger_name(unsigned bit) noexcept
        {
            switch (bit)
            {
            case kTriggerDispatchHeld:
                return "dispatch_mutex-held";
            case kTriggerHeartbeatStale:
                return "heartbeat-stale";
            case kTriggerWriterStalled:
                return "write-queue-stalled";
            case kTriggerLogPending:
                return "server.log-write-pending";
            default:
                return "?";
            }
        }

        std::atomic<bool> g_process_trap_claimed{false};

        const FreezeSignals::HolderSlot* dispatch_of(const Sources& s) noexcept
        {
            return s.block == nullptr ? nullptr : &s.block->holders[FreezeSignals::kDispatchHolder];
        }
        const FreezeSignals::HolderSlot* writer_of(const Sources& s) noexcept
        {
            return s.block == nullptr ? nullptr : &s.block->holders[FreezeSignals::kWriterHolder];
        }
        const FreezeSignals::Ticks* ticks_of(const Sources& s) noexcept
        {
            return s.block == nullptr ? nullptr : &s.block->ticks;
        }
        const FreezeSignals::LogRing* ring_of(const Sources& s) noexcept
        {
            return s.block == nullptr ? nullptr : &s.block->ring;
        }
        const FreezeSignals::LogAppend* append_of(const Sources& s) noexcept
        {
            return s.block == nullptr ? nullptr : &s.block->log_append;
        }
    } // namespace

    // A fixed 1 MB buffer allocated at open(), plus a formatter that calls
    // no CRT printf/locale function and allocates nothing.
    struct Trap::Text
    {
        std::unique_ptr<char[]> buf;
        std::size_t len = 0;
        Platform::RawAppendFile* file = nullptr;

        void flush() noexcept
        {
            if (len > 0 && file != nullptr)
            {
                (void)file->write(buf.get(), len);
                file->flush();
            }
            len = 0;
        }

        void put(std::string_view s) noexcept
        {
            while (!s.empty())
            {
                if (len == kTextCapacity)
                {
                    flush();
                }
                const std::size_t n = (std::min)(kTextCapacity - len, s.size());
                std::memcpy(buf.get() + len, s.data(), n);
                len += n;
                s.remove_prefix(n);
            }
        }

        void ch(char c) noexcept
        {
            if (len == kTextCapacity)
            {
                flush();
            }
            buf[len++] = c;
        }

        void u(std::uint64_t v) noexcept
        {
            char tmp[24];
            int i = 0;
            do
            {
                tmp[i++] = static_cast<char>('0' + v % 10);
                v /= 10;
            } while (v != 0);
            while (i > 0)
            {
                ch(tmp[--i]);
            }
        }

        void i(long long v) noexcept
        {
            if (v < 0)
            {
                ch('-');
                u(static_cast<std::uint64_t>(-(v + 1)) + 1);
            }
            else
            {
                u(static_cast<std::uint64_t>(v));
            }
        }

        void hex(std::uint64_t v, int width = 16) noexcept
        {
            static constexpr char kDigits[] = "0123456789abcdef";
            put("0x");
            char tmp[16];
            int n = 0;
            do
            {
                tmp[n++] = kDigits[v & 0xF];
                v >>= 4;
            } while (v != 0 && n < 16);
            for (int pad = n; pad < width; ++pad)
            {
                ch('0');
            }
            while (n > 0)
            {
                ch(tmp[--n]);
            }
        }

        void two(unsigned v) noexcept
        {
            ch(static_cast<char>('0' + (v / 10) % 10));
            ch(static_cast<char>('0' + v % 10));
        }

        // 2026-10-19T05:12:03.123Z
        void utc(std::uint64_t wall_ms) noexcept
        {
            const auto secs = static_cast<long long>(wall_ms / 1000);
            long long y = 0;
            unsigned m = 0;
            unsigned d = 0;
            civil_from_days(secs / 86400, y, m, d);
            const auto sod = static_cast<unsigned>(secs % 86400);
            i(y);
            ch('-');
            two(m);
            ch('-');
            two(d);
            ch('T');
            two(sod / 3600);
            ch(':');
            two((sod / 60) % 60);
            ch(':');
            two(sod % 60);
            ch('.');
            const auto ms = static_cast<unsigned>(wall_ms % 1000);
            ch(static_cast<char>('0' + ms / 100));
            two(ms % 100);
            ch('Z');
        }

        // Control characters become spaces, so one entry stays one line.
        void quoted(const char* s, std::size_t n) noexcept
        {
            ch('"');
            for (std::size_t k = 0; k < n; ++k)
            {
                const auto c = static_cast<unsigned char>(s[k]);
                if (c < 0x20 || c == 0x7F)
                {
                    ch(' ');
                }
                else if (c == '"')
                {
                    put("\\\"");
                }
                else
                {
                    ch(static_cast<char>(c));
                }
            }
            ch('"');
        }

        void triggers(unsigned bits) noexcept
        {
            bool first = true;
            for (unsigned bit = 1; bit <= kTriggerLogPending; bit <<= 1)
            {
                if ((bits & bit) != 0)
                {
                    if (!first)
                    {
                        ch(',');
                    }
                    put(trigger_name(bit));
                    first = false;
                }
            }
            if (first)
            {
                put("none");
            }
        }
    };

    Trap::Trap(Sources sources, Options options) : sources_(sources), options_(std::move(options)) {}

    Trap::~Trap()
    {
        stop();
        if (file_.is_open() && text_ != nullptr)
        {
            Text& t = *text_;
            t.ch('[');
            t.utc(FreezeSignals::wall_now_ms());
            t.put("] freeze-trap stopped pid=");
            t.i(Storage::current_process_id());
            t.put(" dumps=");
            t.i(dumps_written_.load());
            t.ch('\n');
            t.flush();
        }
    }

    bool Trap::open()
    {
        std::error_code ec;
        std::filesystem::create_directories(options_.dir, ec);
        log_path_ = options_.dir / "freeze.log";
        if (const auto size = std::filesystem::file_size(log_path_, ec); !ec && size > kRotateBytes)
        {
            const auto old = options_.dir / "freeze.log.old";
            std::filesystem::remove(old, ec);
            std::filesystem::rename(log_path_, old, ec);
        }
        if (!file_.open(log_path_))
        {
            return false;
        }
        text_ = std::make_unique<Text>();
        text_->buf = std::make_unique<char[]>(kTextCapacity);
        text_->file = &file_;

        // Dump file names are fixed now, so a dump never builds a path.
        {
            Text stamp_text;
            stamp_text.buf = std::make_unique<char[]>(64);
            stamp_text.utc(FreezeSignals::wall_now_ms());
            std::string stamp(stamp_text.buf.get(), stamp_text.len); // 2026-10-19T05:12:03.123Z
            stamp.erase(std::remove_if(stamp.begin(), stamp.end(), [](char c) { return c == '-' || c == ':'; }), stamp.end());
            stamp = stamp.substr(0, stamp.find('.')) + "Z";
            const std::string pid = std::to_string(Storage::current_process_id());
            for (int n = 0; n < kMaxMinidumpsPerProcess; ++n)
            {
                dump_paths_[n] = options_.dir / ("freeze-" + stamp + "-pid" + pid + "-" + std::to_string(n + 1) + ".dmp");
                dump_path_text_[n] = kaarne::utf8_string(dump_paths_[n]);
            }
        }

        if (options_.capture_stacks)
        {
            (void)stacks_.init();
            stacks_.refresh_modules();
        }
        if (options_.symbolize)
        {
            std::filesystem::path dir = options_.symbol_dir;
            if (dir.empty())
            {
                const auto exe = Platform::self_exe();
                dir = exe.parent_path();
            }
            (void)symbols_.init(dir);
        }

        Text& t = *text_;
        t.ch('[');
        t.utc(FreezeSignals::wall_now_ms());
        t.put("] freeze-trap armed pid=");
        t.i(Storage::current_process_id());
        t.put(" stacks=");
        t.put(options_.capture_stacks && stacks_.supported() ? "yes" : "unsupported");
        t.put(" symbols=");
        t.put(symbols_.ready() ? "yes" : "no");
        t.put(" thresholdsMs dispatch=");
        t.i(kDispatchHeldThresholdMs);
        t.put(" heartbeat=max(");
        t.i(kHeartbeatStaleMs);
        t.put(",interval+");
        t.i(kHeartbeatSlackMs);
        t.put(") writer=");
        t.i(kWriterStalledMs);
        t.put(" logPending=");
        t.i(kLogPendingMs);
        t.put(" repeat=");
        t.i(kRepeatIntervalMs);
        t.put(" maxDumps=");
        t.i(kMaxTextDumpsPerEpisode);
        t.put(" capture-only\n");
        t.flush();
        return true;
    }

    Sample Trap::sample(long long now_ms) const noexcept
    {
        Sample s;
        s.now_ms = now_ms;
        FreezeSignals::HolderSlot::Snapshot snap;
        if (dispatch_of(sources_) != nullptr && dispatch_of(sources_)->read(snap) && snap.held)
        {
            s.dispatch_held = true;
            s.dispatch_since_ms = ns_to_ms(snap.since_steady_ns);
        }
        if (writer_of(sources_) != nullptr && writer_of(sources_)->read(snap) && snap.held)
        {
            s.writer_busy = true;
            s.writer_since_ms = ns_to_ms(snap.since_steady_ns);
        }
        if (ticks_of(sources_) != nullptr)
        {
            const std::uint64_t hb = ticks_of(sources_)->heartbeat_ns.load(std::memory_order_acquire);
            if (hb != 0)
            {
                s.heartbeat_seen = true;
                s.heartbeat_last_ms = ns_to_ms(hb);
                s.heartbeat_interval_ms = static_cast<long long>(ticks_of(sources_)->heartbeat_interval_ms.load(std::memory_order_relaxed));
            }
        }
        if (ring_of(sources_) != nullptr)
        {
            const std::uint64_t next = ring_of(sources_)->next_index();
            const std::uint64_t first = next > FreezeSignals::LogRing::kSlots ? next - FreezeSignals::LogRing::kSlots : 0;
            FreezeSignals::LogRing::Entry entry;
            for (std::uint64_t idx = first; idx < next; ++idx)
            {
                if (ring_of(sources_)->read(idx, entry) && entry.state == FreezeSignals::LogRing::kPending)
                {
                    const long long since = ns_to_ms(entry.steady_ns);
                    if (!s.log_pending || since < s.log_pending_since_ms)
                    {
                        s.log_pending = true;
                        s.log_pending_since_ms = since;
                    }
                }
            }
        }
        if (const FreezeSignals::LogAppend* append = append_of(sources_); append != nullptr)
        {
            const std::uint64_t now_ns = static_cast<std::uint64_t>(now_ms) * 1000000ULL;
            if (const std::uint64_t stall = append->stall_ns(now_ns); stall > 0)
            {
                const long long since = now_ms - ns_to_ms(stall);
                if (!s.log_pending || since < s.log_pending_since_ms)
                {
                    s.log_pending = true;
                    s.log_pending_since_ms = since;
                }
            }
        }
        return s;
    }

    void Trap::tick(long long now_ms) noexcept
    {
        if (!file_.is_open() || text_ == nullptr)
        {
            return;
        }
        const long long now = now_ms < 0 ? ns_to_ms(FreezeSignals::steady_now_ns()) : now_ms;
        const Decision d = detector_.step(sample(now));
        if (d.dump)
        {
            write_dump(d, now);
        }
        else if (d.cleared)
        {
            write_cleared(d);
        }
    }

    void Trap::write_role(Text& t, std::uint32_t tid) noexcept
    {
        if (tid == 0)
        {
            return;
        }
        if (dispatch_snap_.held && dispatch_snap_.os_tid == tid)
        {
            t.put(" [dispatch_mutex HOLDER]");
        }
        if (writer_snap_.held && writer_snap_.os_tid == tid)
        {
            t.put(" [write-queue JOB]");
        }
        for (std::size_t k = 0; k < pending_log_tid_count_; ++k)
        {
            if (pending_log_tids_[k] == tid)
            {
                t.put(" [server.log line queued, unwritten]"); // The logger thread writes it, not this thread
                break;
            }
        }
    }

    void Trap::write_signals(Text& t, long long now_ms) noexcept
    {
        const bool dispatch_ok = dispatch_of(sources_) != nullptr && dispatch_of(sources_)->read(dispatch_snap_);
        if (!dispatch_ok)
        {
            dispatch_snap_ = {};
        }
        t.put("dispatch_mutex: ");
        if (dispatch_of(sources_) == nullptr)
        {
            t.put("(no source)");
        }
        else if (!dispatch_ok)
        {
            t.put("(unstable read: the slot changed on every attempt)");
        }
        else if (dispatch_snap_.held)
        {
            t.put("held=1 heldMs=");
            t.i(now_ms - ns_to_ms(dispatch_snap_.since_steady_ns));
            t.put(" tid=");
            t.u(dispatch_snap_.os_tid);
            t.put(" since=");
            t.utc(dispatch_snap_.since_wall_ms);
            t.put(" label=");
            t.quoted(dispatch_snap_.label, dispatch_snap_.label_len);
        }
        else
        {
            t.put("held=0");
            if (dispatch_snap_.last_release_steady_ns != 0)
            {
                t.put(" lastReleaseAgoMs=");
                t.i(now_ms - ns_to_ms(dispatch_snap_.last_release_steady_ns));
            }
        }
        t.put(" acquisitions=");
        t.u(dispatch_snap_.acquisitions);
        t.ch('\n');

        t.put("heartbeat: ");
        if (ticks_of(sources_) == nullptr)
        {
            t.put("(no source)\n");
        }
        else if (const std::uint64_t hb = ticks_of(sources_)->heartbeat_ns.load(std::memory_order_acquire); hb == 0)
        {
            t.put("never ticked (trigger not armed)\n");
        }
        else
        {
            const auto interval = static_cast<long long>(ticks_of(sources_)->heartbeat_interval_ms.load(std::memory_order_relaxed));
            t.put("lastAgoMs=");
            t.i(now_ms - ns_to_ms(hb));
            t.put(" intervalMs=");
            t.i(interval);
            t.put(" limitMs=");
            t.i(heartbeat_limit_ms(interval));
            t.ch('\n');
        }

        const bool writer_ok = writer_of(sources_) != nullptr && writer_of(sources_)->read(writer_snap_);
        if (!writer_ok)
        {
            writer_snap_ = {};
        }
        t.put("write_queue: ");
        if (writer_of(sources_) == nullptr)
        {
            t.put("(no source)");
        }
        else if (!writer_ok)
        {
            t.put("(unstable read)");
        }
        else if (writer_snap_.held)
        {
            t.put("busy=1 runningMs=");
            t.i(now_ms - ns_to_ms(writer_snap_.since_steady_ns));
            t.put(" tid=");
            t.u(writer_snap_.os_tid);
            t.put(" label=");
            t.quoted(writer_snap_.label, writer_snap_.label_len);
        }
        else
        {
            t.put("busy=0");
            if (writer_snap_.last_release_steady_ns != 0)
            {
                t.put(" lastDoneAgoMs=");
                t.i(now_ms - ns_to_ms(writer_snap_.last_release_steady_ns));
            }
        }
        t.put(" jobs=");
        t.u(writer_snap_.acquisitions);
        t.ch('\n');

        if (ticks_of(sources_) != nullptr)
        {
            const FreezeSignals::Ticks& k = *ticks_of(sources_);
            t.put("http: inFlight=");
            t.i(k.http_in_flight.load(std::memory_order_relaxed));
            t.put(" requests=");
            t.u(k.http_requests.load(std::memory_order_relaxed));
            const std::uint64_t start = k.http_start_ns.load(std::memory_order_relaxed);
            const std::uint64_t done = k.http_done_ns.load(std::memory_order_relaxed);
            t.put(" lastStartAgoMs=");
            if (start == 0)
            {
                t.put("never");
            }
            else
            {
                t.i(now_ms - ns_to_ms(start));
            }
            t.put(" lastDoneAgoMs=");
            if (done == 0)
            {
                t.put("never");
            }
            else
            {
                t.i(now_ms - ns_to_ms(done));
            }
            t.ch('\n');
        }

        pending_log_tid_count_ = 0;
        if (ring_of(sources_) != nullptr)
        {
            const FreezeSignals::LogRing& ring = *ring_of(sources_);
            const std::uint64_t next = ring.next_index();
            const std::uint64_t first = next > FreezeSignals::LogRing::kSlots ? next - FreezeSignals::LogRing::kSlots : 0;
            std::uint64_t pending = 0;
            long long oldest = -1;
            FreezeSignals::LogRing::Entry entry;
            for (std::uint64_t idx = first; idx < next; ++idx)
            {
                if (ring.read(idx, entry) && entry.state == FreezeSignals::LogRing::kPending)
                {
                    ++pending;
                    const long long age = now_ms - ns_to_ms(entry.steady_ns);
                    oldest = (std::max)(oldest, age);
                    bool known = false;
                    for (std::size_t k = 0; k < pending_log_tid_count_; ++k)
                    {
                        known = known || pending_log_tids_[k] == entry.os_tid;
                    }
                    if (!known && pending_log_tid_count_ < std::size(pending_log_tids_))
                    {
                        pending_log_tids_[pending_log_tid_count_++] = entry.os_tid;
                    }
                }
            }
            t.put("server.log: linesLogged=");
            t.u(next);
            t.put(" ringDropped=");
            t.u(ring.dropped());
            t.put(" pendingWrites=");
            t.u(pending);
            if (oldest >= 0)
            {
                t.put(" oldestPendingMs=");
                t.i(oldest);
            }
            t.ch('\n');
        }
        if (const FreezeSignals::LogAppend* append = append_of(sources_); append != nullptr)
        {
            const std::uint64_t now_ns = static_cast<std::uint64_t>(now_ms) * 1000000ULL;
            const std::uint64_t start = append->last_start_ns.load(std::memory_order_relaxed);
            const std::uint64_t end = append->last_end_ns.load(std::memory_order_relaxed);
            const std::uint64_t since = append->in_flight_since_ns.load(std::memory_order_relaxed);
            t.put("server.log append I/O: inFlight=");
            t.i(append->in_flight.load(std::memory_order_relaxed));
            t.put(" inFlightForMs=");
            t.i(since == 0 ? 0 : now_ms - ns_to_ms(since));
            t.put(" stallMs=");
            t.i(ns_to_ms(append->stall_ns(now_ns)));
            t.put(" lastStartAgoMs=");
            t.i(start == 0 ? -1 : now_ms - ns_to_ms(start));
            t.put(" lastEndAgoMs=");
            t.i(end == 0 ? -1 : now_ms - ns_to_ms(end));
            t.put(" completed=");
            t.u(append->completed.load(std::memory_order_relaxed));
            t.ch('\n');
        }
        if (const FreezeSignals::Ticks* k = ticks_of(sources_); k != nullptr)
        {
            const std::uint64_t wd = k->hang_watchdog_ns.load(std::memory_order_relaxed);
            const std::uint64_t drain = k->transcript_drain_ns.load(std::memory_order_relaxed);
            t.put("other ticks: hangWatchdogAgoMs=");
            t.i(wd == 0 ? -1 : now_ms - ns_to_ms(wd));
            t.put(" transcriptDrainAgoMs=");
            t.i(drain == 0 ? -1 : now_ms - ns_to_ms(drain));
            t.put(" (-1 = never ticked)\n");
        }
        t.put("not captured (follow-up, needs ProcessSupervisor.cpp): per-reader-thread state reading|post-eof|waiting-process\n");
        t.put("capture-only: the trap records and leaves the process running\n");
    }

    void Trap::write_ring(Text& t, long long now_ms) noexcept
    {
        if (ring_of(sources_) == nullptr)
        {
            return;
        }
        const FreezeSignals::LogRing& ring = *ring_of(sources_);
        const std::uint64_t next = ring.next_index();
        const std::uint64_t first = next > FreezeSignals::LogRing::kSlots ? next - FreezeSignals::LogRing::kSlots : 0;
        t.put("--- P0 server.log ring: last ");
        t.u(next - first);
        t.put(" lines handed to the logger, oldest first (state: done = its write returned) ---\n");
        FreezeSignals::LogRing::Entry entry;
        for (std::uint64_t idx = first; idx < next; ++idx)
        {
            t.ch('#');
            t.u(idx);
            if (!ring.read(idx, entry))
            {
                t.put(" (being written or already overwritten)\n");
                continue;
            }
            t.ch(' ');
            t.utc(entry.wall_ms);
            t.put(" tid=");
            t.u(entry.os_tid);
            if (entry.state == FreezeSignals::LogRing::kPending)
            {
                t.put(" PENDING ageMs=");
                t.i(now_ms - ns_to_ms(entry.steady_ns));
            }
            else if (entry.state == FreezeSignals::LogRing::kFailed)
            {
                t.put(" failed");
            }
            else
            {
                t.put(" done");
            }
            t.ch(' ');
            t.quoted(entry.text, entry.len);
            if (entry.full_len > entry.len)
            {
                t.put("...(+");
                t.u(entry.full_len - entry.len);
                t.put(" bytes)");
            }
            t.ch('\n');
        }
    }

    void Trap::write_dump(const Decision& d, long long now_ms) noexcept
    {
        Text& t = *text_;
        t.put("\n===== FREEZE-TRAP dump ");
        t.i(d.dump_number);
        t.ch('/');
        t.i(kMaxTextDumpsPerEpisode);
        t.put(" pid=");
        t.i(Storage::current_process_id());
        t.put(" utc=");
        t.utc(FreezeSignals::wall_now_ms());
        t.put(" episodeMs=");
        t.i(d.episode_ms);
        t.put(" trigger=");
        t.triggers(d.triggers);
        t.put(" =====\n");
        write_signals(t, now_ms);
        t.flush();
        write_ring(t, now_ms);
        t.flush();

        const bool stacks = options_.capture_stacks && stacks_.supported();
        if (stacks)
        {
            stacks_.refresh_modules();
            const std::size_t n = stacks_.capture_registers();
            t.put("--- P1 threads: registers + stack copy (");
            t.u(n);
            t.put(" captured; ");
            t.u(stacks_.threads_seen());
            t.put(" threads in the process; this trap thread tid=");
            t.u(Platform::current_os_thread_id());
            t.put(" excluded) ---\n");
            for (std::size_t k = 0; k < n; ++k)
            {
                const Platform::CapturedThread& th = stacks_.thread(k);
                t.put("tid=");
                t.u(th.tid);
                write_role(t, th.tid);
                if (!th.captured)
                {
                    t.put(" NOT captured error=");
                    t.u(th.error);
                    t.ch('\n');
                    continue;
                }
                t.put(" pc=");
                t.hex(th.pc);
                t.put(" sp=");
                t.hex(th.sp);
                t.put(" fp=");
                t.hex(th.fp);
                t.put(" priorSuspendCount=");
                t.u(th.prior_suspend_count);
                t.put(" stackBytes=");
                t.u(th.stack_bytes);
                if (th.stack_truncated)
                {
                    t.put(" (truncated)");
                }
                t.ch('\n');
            }
            t.flush();

            stacks_.unwind();
            t.put("--- P2 raw stacks: address module+offset (symbolise offline: resolve each module+offset against the .pdb that matches this build) ---\n");
            for (std::size_t k = 0; k < n; ++k)
            {
                const Platform::CapturedThread& th = stacks_.thread(k);
                if (!th.captured)
                {
                    continue;
                }
                t.put("thread tid=");
                t.u(th.tid);
                write_role(t, th.tid);
                t.ch('\n');
                for (std::uint32_t f = 0; f < th.frame_count; ++f)
                {
                    t.put("  #");
                    t.ch(static_cast<char>('0' + (f / 10) % 10));
                    t.ch(static_cast<char>('0' + f % 10));
                    t.ch(' ');
                    t.hex(th.frames[f]);
                    if (const Platform::CapturedModule* m = stacks_.find_module(th.frames[f]); m != nullptr)
                    {
                        t.ch(' ');
                        t.put(m->name);
                        t.put("+");
                        t.hex(th.frames[f] - m->base, 1);
                    }
                    t.ch('\n');
                }
            }
            t.flush();
        }
        else
        {
            t.put("--- P1/P2 thread stacks: ");
            t.put(options_.capture_stacks ? "unsupported on this platform" : "disabled");
            t.put(" ---\n");
        }

        // P3 before P4: both use DbgHelp; the .dmp is the evidence that
        // survives a symbolisation hang (Overseer condition, design review).
        //
        // LOCK/LIFECYCLE RULE: with default options nothing on this thread
        // calls an API that suspends other threads of the daemon or waits
        // without a bound. P1 suspends ONE thread at a time, for
        // GetThreadContext + a stack copy only (win32/FreezeDump.cpp
        // capture_registers). MiniDumpWriteDump on the own process suspends
        // every other thread and has no bound: if a suspended thread holds a
        // lock the dumper needs, the process never runs again. Opt-in only
        // (KAARNE_FREEZE_TRAP_MINIDUMP=1).
        t.put("--- P3 minidump: ");
        if (!options_.write_minidumps)
        {
            t.put("disabled (opt-in: KAARNE_FREEZE_TRAP_MINIDUMP=1; an in-process dump can hang the daemon) ---\n");
        }
        else if (!d.minidump)
        {
            t.put(minidumps_written_ >= kMaxMinidumpsPerProcess ? "skipped (per-process cap reached)" : "skipped (only the first dump of an episode)");
            t.put(" ---\n");
        }
        else if (minidumps_written_ >= kMaxMinidumpsPerProcess)
        {
            t.put("skipped (per-process cap reached) ---\n");
        }
        else
        {
            const int n = minidumps_written_++;
            const std::filesystem::path& path = dump_paths_[n];
            t.put("writing path=");
            t.quoted(dump_path_text_[n].data(), dump_path_text_[n].size());
            t.put(" ---\n");
            t.flush();
            std::uint64_t bytes = 0;
            const bool ok = options_.minidump_writer != nullptr ? options_.minidump_writer(path, bytes)
                                                                 : Platform::write_process_minidump(path, bytes);
            t.put(ok ? "minidump ok n=" : "minidump FAILED or unsupported n=");
            t.i(minidumps_written_);
            t.put(" bytes=");
            t.u(bytes);
            t.ch('\n');
        }
        t.flush();

        if (stacks && options_.symbolize && symbols_.ready())
        {
            symbols_.refresh_modules();
            t.put("--- P4 symbols (DbgHelp) ---\n");
            char name[256];
            char file[160];
            for (std::size_t k = 0; k < stacks_.thread_count(); ++k)
            {
                const Platform::CapturedThread& th = stacks_.thread(k);
                if (!th.captured)
                {
                    continue;
                }
                t.put("thread tid=");
                t.u(th.tid);
                write_role(t, th.tid);
                t.ch('\n');
                for (std::uint32_t f = 0; f < th.frame_count; ++f)
                {
                    // A return address points just past its call: look up
                    // the byte before it so the line is the call's own.
                    const std::uint64_t lookup = f == 0 ? th.frames[f] : th.frames[f] - 1;
                    std::uint64_t displacement = 0;
                    std::uint32_t line = 0;
                    t.put("  #");
                    t.ch(static_cast<char>('0' + (f / 10) % 10));
                    t.ch(static_cast<char>('0' + f % 10));
                    t.ch(' ');
                    const Platform::CapturedModule* m = stacks_.find_module(th.frames[f]);
                    if (m != nullptr)
                    {
                        t.put(m->name);
                        t.ch('!');
                    }
                    if (symbols_.symbolize(lookup, name, sizeof(name), displacement, file, sizeof(file), line))
                    {
                        t.put(name);
                        t.put("+");
                        t.hex(displacement + (f == 0 ? 0 : 1), 1);
                        if (line != 0)
                        {
                            t.put(" (");
                            t.put(file);
                            t.ch(':');
                            t.u(line);
                            t.ch(')');
                        }
                    }
                    else
                    {
                        t.hex(th.frames[f]);
                    }
                    t.ch('\n');
                }
                t.flush();
            }
        }
        else
        {
            t.put("--- P4 symbols: ");
            t.put(!stacks ? "no stacks" : !options_.symbolize ? "disabled" : "DbgHelp not initialised (no .pdb?)");
            t.put(" ---\n");
        }
        if (stacks)
        {
            stacks_.release_copies();
        }
        t.put("===== end dump ");
        t.i(d.dump_number);
        t.put(" =====\n");
        t.flush();
        dumps_written_.fetch_add(1);
    }

    void Trap::write_cleared(const Decision& d) noexcept
    {
        Text& t = *text_;
        t.put("===== FREEZE-TRAP cleared utc=");
        t.utc(FreezeSignals::wall_now_ms());
        t.put(" episodeMs=");
        t.i(d.episode_ms);
        t.put(" dumps=");
        t.i(d.episode_dumps);
        t.put(" =====\n");
        t.flush();
    }

    void Trap::start_thread()
    {
        if (thread_.joinable())
        {
            return;
        }
        // A plain sleep loop: not even a private mutex/condition variable.
        thread_ = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested())
            {
                for (long long slept = 0; slept < kSampleIntervalMs && !stop.stop_requested(); slept += 100)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                if (stop.stop_requested())
                {
                    return;
                }
                tick();
            }
        });
    }

    void Trap::stop() noexcept
    {
        if (thread_.joinable())
        {
            thread_.request_stop();
            thread_.join();
        }
    }

    bool disabled_by_env()
    {
        const auto value = brand_env("FREEZE_TRAP");
        return value.has_value() && *value == "0";
    }

    bool selftest_requested()
    {
        const auto value = brand_env("FREEZE_TRAP_SELFTEST");
        return value.has_value() && *value == "1";
    }

    bool minidump_opted_in()
    {
        const auto value = brand_env("FREEZE_TRAP_MINIDUMP");
        return value.has_value() && *value == "1";
    }

    bool claim_process_trap() noexcept
    {
        bool expected = false;
        return g_process_trap_claimed.compare_exchange_strong(expected, true);
    }

    void release_process_trap() noexcept
    {
        g_process_trap_claimed.store(false);
    }

    std::unique_ptr<Trap> start_process_trap()
    {
        // The live log moved to
        // <root>/.kaarne/logs/recent/, which the daemon's startup roll-up
        // empties -- the dumps stay in <root>/.kaarne, where they always were.
        std::filesystem::path dir;
        if (const std::string kaarne_dir = kaarne::shared_server_log_kaarne_dir(); !kaarne_dir.empty())
        {
            dir = kaarne::path_from_utf8(kaarne_dir);
        }
        if (dir.empty())
        {
            std::error_code ec;
            const std::filesystem::path relative(kaarne::brand_dir_name_under(std::filesystem::path(".")));
            dir = std::filesystem::absolute(relative, ec);
            if (ec)
            {
                dir = relative;
            }
        }
        auto trap = std::make_unique<Trap>(Sources::process(), Options{.dir = dir, .write_minidumps = minidump_opted_in()});
        if (!trap->open())
        {
            return nullptr;
        }
        trap->start_thread();
        return trap;
    }
} // namespace kaarne::Mcp::FreezeTrap
