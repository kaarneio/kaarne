// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/LockTrace.hpp"
#include "kaarne/FreezeSignals.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/LogPath.hpp"

#include <atomic>
#include <charconv>
#include <cstdio>
#include <ctime>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace kaarne::Storage
{
    long long lock_trace_threshold_ms()
    {
        constexpr long long kDefaultMs = 1000;
        const auto value = brand_env("LOCK_TRACE_MS");
        if (!value || value->empty())
        {
            return kDefaultMs;
        }
        long long parsed = 0;
        const auto result = std::from_chars(value->data(), value->data() + value->size(), parsed);
        if (result.ec != std::errc{} || parsed < 0)
        {
            return kDefaultMs;
        }
        return parsed;
    }

    long long current_process_id()
    {
#ifdef _WIN32
        return static_cast<long long>(GetCurrentProcessId());
#else
        return static_cast<long long>(getpid());
#endif
    }

    std::string current_transport()
    {
        const auto value = brand_env("HTTP_PORT");
        if (!value)
        {
            return "stdio";
        }
        int port = 0;
        const auto result = std::from_chars(value->data(), value->data() + value->size(), port);
        if (result.ec == std::errc{} && port > 0 && port <= 65535)
        {
            return "http";
        }
        return "stdio";
    }

    std::string format_source_location(const std::source_location& loc)
    {
        const std::string_view file(loc.file_name());
        const auto pos = file.find_last_of("/\\");
        const std::string_view base = pos == std::string_view::npos ? file : file.substr(pos + 1);
        return std::string(base) + ":" + std::to_string(loc.line());
    }

    void append_lock_trace_log(std::string_view line)
    {
        // Root resolution + the whole candidate/
        // fallback chain now lives in kaarne::append_server_log_line() (one
        // resolver shared by every write_*_log helper in this codebase,
        // not just this one). A trace line landing somewhere is still
        // better than losing it silently; this appender must never throw
        // or fail a caller's real work over a diagnostic write.
        // The whole line in one append-only write, so a
        // concurrent writer can no longer tear it.
        kaarne::append_server_log_line(line);
    }

    void ActivityMarker::begin(std::string label)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (depth_ == 0)
        {
            info_ = Info{std::move(label), std::chrono::steady_clock::now(), std::this_thread::get_id()};
            if (FreezeSignals::HolderSlot* slot = FreezeSignals::holder_slot(freeze_slot_.load(std::memory_order_acquire)); slot != nullptr)
            {
                slot->publish(info_->label);
            }
        }
        ++depth_;
    }

    void ActivityMarker::end()
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (depth_ > 0)
        {
            --depth_;
        }
        if (depth_ == 0)
        {
            if (info_.has_value())
            {
                if (FreezeSignals::HolderSlot* slot = FreezeSignals::holder_slot(freeze_slot_.load(std::memory_order_acquire)); slot != nullptr)
                {
                    slot->clear();
                }
            }
            info_.reset();
        }
    }

    std::optional<ActivityMarker::Info> ActivityMarker::snapshot() const
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return info_;
    }

    long long hang_watchdog_threshold_ms()
    {
        constexpr long long kDefaultMs = 30000;
        const auto value = brand_env("HANG_WATCHDOG_MS");
        if (!value || value->empty())
        {
            return kDefaultMs;
        }
        long long parsed = 0;
        const auto result = std::from_chars(value->data(), value->data() + value->size(), parsed);
        if (result.ec != std::errc{} || parsed < 0)
        {
            return kDefaultMs;
        }
        return parsed;
    }

    long long hang_watchdog_sample_ms()
    {
        constexpr long long kDefaultMs = 5000;
        const auto value = brand_env("HANG_WATCHDOG_SAMPLE_MS");
        if (!value || value->empty())
        {
            return kDefaultMs;
        }
        long long parsed = 0;
        const auto result = std::from_chars(value->data(), value->data() + value->size(), parsed);
        if (result.ec != std::errc{} || parsed <= 0)
        {
            return kDefaultMs;
        }
        return parsed;
    }

    namespace
    {
        std::atomic<bool>& slow_hang_watchdog_sample_flag()
        {
            static std::atomic<bool> flag{false};
            return flag;
        }
    } // namespace

    void set_slow_hang_watchdog_sample_for_test(bool slow)
    {
        slow_hang_watchdog_sample_flag().store(slow, std::memory_order_relaxed);
    }

    bool slow_hang_watchdog_sample_for_test()
    {
        return slow_hang_watchdog_sample_flag().load(std::memory_order_relaxed);
    }

    namespace
    {
        std::atomic<unsigned> http_pool_base_override{0};
        std::atomic<unsigned> http_pool_max_override{0};
        std::atomic<int> http_workers_busy_count{0};
        std::atomic<int> http_long_polls_count{0};
        thread_local bool t_is_http_worker = false;
    } // namespace

    unsigned http_thread_pool_total()
    {
        if (const unsigned overridden = http_pool_base_override.load(); overridden > 0)
        {
            return overridden;
        }
        const unsigned hw = std::thread::hardware_concurrency();
        return hw > 8 ? hw : 8;
    }

    unsigned http_thread_pool_max()
    {
        if (const unsigned overridden = http_pool_max_override.load(); overridden > 0)
        {
            return overridden;
        }
        return http_thread_pool_total() * 4;
    }

    void set_http_thread_pool_for_test(unsigned base, unsigned max)
    {
        http_pool_base_override.store(base);
        http_pool_max_override.store(max);
    }

    void note_http_worker_job_begin() { http_workers_busy_count.fetch_add(1, std::memory_order_relaxed); }
    void note_http_worker_job_end() { http_workers_busy_count.fetch_sub(1, std::memory_order_relaxed); }
    int http_workers_busy() { return http_workers_busy_count.load(std::memory_order_relaxed); }

    bool current_thread_is_http_worker() { return t_is_http_worker; }
    void set_current_thread_is_http_worker(bool value) { t_is_http_worker = value; }

    unsigned http_long_poll_budget() { return http_thread_pool_total(); }
    int http_long_polls_in_flight() { return http_long_polls_count.load(std::memory_order_relaxed); }

    LongPollSlot::LongPollSlot()
    {
        if (!t_is_http_worker)
        {
            return; // inert: this wait occupies no daemon pool worker
        }
        counted_ = true;
        // fetch_add first, then compare the PRE-increment value: two
        // concurrent entrants can never both see "one slot left".
        const int before = http_long_polls_count.fetch_add(1, std::memory_order_relaxed);
        admitted_ = before < static_cast<int>(http_long_poll_budget());
    }

    LongPollSlot::~LongPollSlot()
    {
        if (counted_)
        {
            http_long_polls_count.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    namespace
    {
        std::atomic<int>& hang_watchdog_sample_count_flag()
        {
            static std::atomic<int> count{0};
            return count;
        }
    } // namespace

    void reset_hang_watchdog_sample_count_for_test()
    {
        hang_watchdog_sample_count_flag().store(0, std::memory_order_relaxed);
    }

    int hang_watchdog_sample_count_for_test()
    {
        return hang_watchdog_sample_count_flag().load(std::memory_order_relaxed);
    }

    void increment_hang_watchdog_sample_count_for_test()
    {
        hang_watchdog_sample_count_flag().fetch_add(1, std::memory_order_relaxed);
    }

    // ---------------------------------------------------------------
    // See each declaration's own
    // LockTrace.hpp comment.
    // ---------------------------------------------------------------

    long long hang_watchdog_escalate_ms()
    {
        return hang_watchdog_threshold_ms() * 10;
    }

    namespace
    {
        thread_local const std::string* t_thread_dispatch_label = nullptr;
    } // namespace

    void set_thread_dispatch_label(const std::string* label) noexcept
    {
        t_thread_dispatch_label = label;
    }

    const std::string* thread_dispatch_label() noexcept
    {
        return t_thread_dispatch_label;
    }

    namespace
    {
        thread_local const std::string* t_thread_route_label = nullptr;
        thread_local std::string* t_thread_route_sink = nullptr;
    } // namespace

    const std::string* thread_route_label() noexcept
    {
        return t_thread_route_label;
    }

    std::string current_route_label_copy()
    {
        return t_thread_route_label != nullptr ? *t_thread_route_label : std::string{};
    }

    void set_thread_route_sink(std::string* sink) noexcept
    {
        t_thread_route_sink = sink;
    }

    std::string* thread_route_sink() noexcept
    {
        return t_thread_route_sink;
    }

    ScopedRouteLabel::ScopedRouteLabel(std::string label)
        : label_(std::move(label)), previous_(t_thread_route_label)
    {
        t_thread_route_label = &label_;
        if (t_thread_route_sink != nullptr)
        {
            *t_thread_route_sink = label_;
        }
    }

    ScopedRouteLabel::~ScopedRouteLabel()
    {
        t_thread_route_label = previous_;
    }

    std::string route_log_suffix(const std::string& route)
    {
        return route.empty() ? std::string{} : " route=\"" + route + "\"";
    }

    std::uint64_t SlowIoSpans::begin(std::string label, std::string site, std::chrono::milliseconds budget)
    {
        Info info{
            .label = std::move(label),
            .site = std::move(site),
            .since = std::chrono::steady_clock::now(),
            .budget = budget,
            .tid = std::this_thread::get_id(),
        };
        const std::lock_guard<std::mutex> lock(mutex_);
        const std::uint64_t id = next_id_++;
        info.id = id;
        spans_.emplace(id, std::move(info));
        return id;
    }

    void SlowIoSpans::set_budget(std::uint64_t id, std::chrono::milliseconds budget)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (auto it = spans_.find(id); it != spans_.end())
        {
            it->second.budget = budget;
        }
    }

    void SlowIoSpans::end(std::uint64_t id)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        spans_.erase(id);
    }

    std::vector<SlowIoSpans::Info> SlowIoSpans::snapshot() const
    {
        std::vector<Info> out;
        const std::lock_guard<std::mutex> lock(mutex_);
        out.reserve(spans_.size());
        for (const auto& [id, info] : spans_)
        {
            out.push_back(info);
        }
        return out;
    }

    // Deliberately leaked (never destroyed): a detached/late thread ending
    // a span or ticking a slot during static destruction must never touch
    // an already-destroyed registry.
    SlowIoSpans& slow_io_spans()
    {
        static auto* registry = new SlowIoSpans();
        return *registry;
    }

    namespace
    {
        [[nodiscard]] long long steady_now_ns() noexcept
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }
    } // namespace

    std::shared_ptr<ProgressTripwire::Slot> ProgressTripwire::register_slot(std::string name, std::chrono::milliseconds cadence)
    {
        auto slot = std::make_shared<Slot>();
        slot->name = std::move(name);
        slot->cadence_ms.store(cadence.count(), std::memory_order_relaxed);
        slot->last_tick_ns.store(steady_now_ns(), std::memory_order_relaxed);
        const std::lock_guard<std::mutex> lock(mutex_);
        slots_.push_back(slot);
        return slot;
    }

    void ProgressTripwire::unregister_slot(const std::shared_ptr<Slot>& slot)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        std::erase(slots_, slot);
    }

    std::vector<ProgressTripwire::Info> ProgressTripwire::snapshot() const
    {
        std::vector<Info> out;
        const std::lock_guard<std::mutex> lock(mutex_);
        out.reserve(slots_.size());
        for (const auto& slot : slots_)
        {
            out.push_back(Info{
                .name = slot->name,
                .cadence = std::chrono::milliseconds{slot->cadence_ms.load(std::memory_order_relaxed)},
                .last_tick = std::chrono::steady_clock::time_point{std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::nanoseconds{slot->last_tick_ns.load(std::memory_order_relaxed)})},
                .identity = slot.get(),
            });
        }
        return out;
    }

    ProgressTripwire& progress_tripwire()
    {
        static auto* registry = new ProgressTripwire();
        return *registry;
    }

    ScopedProgressSlot::ScopedProgressSlot(std::string name, std::chrono::milliseconds cadence)
        : slot_(progress_tripwire().register_slot(std::move(name), cadence))
    {
    }

    ScopedProgressSlot::~ScopedProgressSlot()
    {
        progress_tripwire().unregister_slot(slot_);
    }

    void ScopedProgressSlot::tick() noexcept
    {
        slot_->last_tick_ns.store(steady_now_ns(), std::memory_order_relaxed);
    }

    void ScopedProgressSlot::set_cadence(std::chrono::milliseconds cadence) noexcept
    {
        slot_->cadence_ms.store(cadence.count(), std::memory_order_relaxed);
    }

    namespace
    {
        std::atomic<HangStopHandler>& hang_stop_handler_slot()
        {
            static std::atomic<HangStopHandler> handler{nullptr};
            return handler;
        }
    } // namespace

    void set_hang_stop_handler(HangStopHandler handler) noexcept
    {
        hang_stop_handler_slot().store(handler);
    }

    bool invoke_hang_stop_handler(const char* reason)
    {
        const HangStopHandler handler = hang_stop_handler_slot().load();
        if (handler == nullptr)
        {
            return false;
        }
        handler(reason);
        return true;
    }
} // namespace kaarne::Storage
