// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/AsyncLog.hpp"

#include "kaarne/FreezeSignals.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Platform/FreezeDump.hpp"
#include "kaarne/Platform/LogFile.hpp"
#include "kaarne/Platform/Time.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace kaarne::AsyncLog
{
    namespace
    {
        // One WriteFile carries at most this many bytes of whole lines.
        constexpr std::size_t kMaxWriteBytes = std::size_t{256} * 1024;
        // How often (at most) the logger re-checks the live file's identity
        // and size before a write.
        constexpr auto kCheckInterval = std::chrono::seconds(1);
        // A presence lock held exclusively by another process's roll-up:
        // retry cadence (the lines stay queued meanwhile).
        constexpr auto kBusyRetry = std::chrono::milliseconds(50);
        // ...and how long one batch keeps retrying before its lines are failed.
        constexpr auto kBusyGiveUp = std::chrono::seconds(120);
        // Roll-up streaming chunk.
        constexpr std::size_t kRollupChunk = std::size_t{1} * 1024 * 1024;

        [[nodiscard]] std::int64_t wall_ms_now() noexcept
        {
            return static_cast<std::int64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        }

        // The file primitives the logger thread uses (never a caller):
        // Platform/LogFile.hpp.
        using File = Platform::LogFile;
        using FileId = Platform::FileIdentity;
        using Mode = Platform::LogFile::Mode;

        // "[YYYY-MM-DD HH:MM:SSZ" -- a stamp the roll-up can date a line by.
        [[nodiscard]] bool line_date(std::string_view line, std::string& date) noexcept
        {
            if (line.size() < 11 || line[0] != '[')
            {
                return false;
            }
            for (std::size_t k = 1; k <= 10; ++k)
            {
                const char c = line[k];
                const bool dash = k == 5 || k == 8;
                if (dash ? c != '-' : (c < '0' || c > '9'))
                {
                    return false;
                }
            }
            date.assign(line.substr(1, 10));
            return true;
        }

        [[nodiscard]] std::string utc_date_now()
        {
            std::tm utc{};
            char out[16] = "unknown-date";
            if (Platform::utc_tm(std::time(nullptr), utc))
            {
                std::strftime(out, sizeof(out), "%Y-%m-%d", &utc);
            }
            return out;
        }

        // ------------------------------------------------------------------
        // The queue and the logger thread.
        // ------------------------------------------------------------------
        struct Entry
        {
            enum Kind : std::uint8_t
            {
                kLine = 0,
                kRollup = 1,
                kReport = 2,
            };
            std::uint64_t seq = 0;
            std::int64_t wall_ms = 0;
            std::uint64_t token = 0; // FreezeSignals log-ring token (0 = none)
            std::uint32_t tid = 0;
            Kind kind = kLine;
            std::string text;
            std::string key;
        };

        struct HelperCounts
        {
            std::uint64_t events[4] = {};
            std::vector<std::pair<std::string, std::uint64_t>> labels; // at most kMaxLabels
            std::uint64_t other = 0;
            [[nodiscard]] bool empty() const noexcept
            {
                return events[0] == 0 && events[1] == 0 && events[2] == 0 && events[3] == 0;
            }
        };
        constexpr std::size_t kMaxLabels = 16;

        class Logger
        {
        public:
            Logger() : ring_(kQueueCapacity), pid_(Platform::current_process_id()) {}

            void enqueue(Entry&& e) noexcept
            {
                start();
                const std::size_t size = e.text.size() + e.key.size() + 64;
                {
                    std::lock_guard<std::mutex> lock(mutex_); // THE leaf lock: nothing below takes another, nothing does I/O
                    e.seq = next_seq_.fetch_add(1, std::memory_order_acq_rel);
                    e.wall_ms = wall_ms_now(); // the event time, taken at the call -- under the lock, so file order == time order
                    while (count_ > 0 && (count_ == ring_.size() || bytes_ + size > kQueueMaxBytes))
                    {
                        evict_oldest_locked();
                    }
                    Entry& slot = ring_[(head_ + count_) % ring_.size()];
                    slot = std::move(e);
                    ++count_;
                    bytes_ += size;
                }
                enqueued_.fetch_add(1, std::memory_order_relaxed);
                work_cv_.notify_one();
            }

            bool flush(std::chrono::milliseconds timeout) noexcept
            {
                if (logger_tid_.load(std::memory_order_acquire) == Platform::current_os_thread_id())
                {
                    return false; // the logger thread can never wait for itself
                }
                // An atomic read, never mutex_: a crash handler flushing while
                // the crashed thread held the queue lock must still time out.
                const std::uint64_t target = next_seq_.load(std::memory_order_acquire) - 1;
                return wait_done(target, timeout);
            }

            bool wait_done(std::uint64_t target, std::chrono::milliseconds timeout) noexcept
            {
                if (done_seq_.load(std::memory_order_acquire) >= target)
                {
                    return true;
                }
                if (!started_flag_.load(std::memory_order_acquire))
                {
                    return false;
                }
                std::unique_lock<std::mutex> lock(done_mutex_);
                return done_cv_.wait_for(lock, timeout, [&] { return done_seq_.load(std::memory_order_acquire) >= target; });
            }

            [[nodiscard]] Stats stats() const noexcept
            {
                return Stats{enqueued_.load(std::memory_order_relaxed), written_.load(std::memory_order_relaxed),
                             dropped_.load(std::memory_order_relaxed), failed_.load(std::memory_order_relaxed),
                             rotations_.load(std::memory_order_relaxed)};
            }

            void count_helper(HelperEvent event, std::string_view label) noexcept
            {
                try
                {
                    // One word, bounded: "context-rotation <session>" and
                    // "merge-admission classify <sha>" must not explode the tally.
                    const std::size_t space = label.find(' ');
                    std::string_view word = label.substr(0, space);
                    word = word.substr(0, 40);
                    std::lock_guard<std::mutex> lock(helper_mutex_); // leaf
                    ++helpers_.events[static_cast<int>(event)];
                    if (event != HelperEvent::spawn)
                    {
                        return;
                    }
                    for (auto& [name, n] : helpers_.labels)
                    {
                        if (name == word)
                        {
                            ++n;
                            return;
                        }
                    }
                    if (helpers_.labels.size() < kMaxLabels)
                    {
                        helpers_.labels.emplace_back(std::string(word), 1);
                    }
                    else
                    {
                        ++helpers_.other;
                    }
                }
                catch (...)
                {
                }
            }

            void set_hook(Testing::WriteHook hook) noexcept
            {
                hook_.store(hook, std::memory_order_release);
            }
            void set_roll_bytes(std::uint64_t bytes) noexcept
            {
                roll_bytes_.store(bytes == 0 ? kRollBytes : bytes, std::memory_order_relaxed);
            }
            [[nodiscard]] std::uint32_t logger_tid() const noexcept
            {
                return logger_tid_.load(std::memory_order_acquire);
            }

            [[nodiscard]] std::optional<std::string> rollup_result(std::uint64_t seq)
            {
                std::lock_guard<std::mutex> lock(rollup_mutex_);
                if (rollup_seq_ == seq)
                {
                    return rollup_text_;
                }
                return std::nullopt;
            }

            [[nodiscard]] std::uint64_t enqueue_command(Entry::Kind kind)
            {
                Entry e;
                e.kind = kind;
                e.tid = Platform::current_os_thread_id();
                e.key = server_log_resolution_key();
                start();
                std::uint64_t seq = 0;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    e.seq = seq = next_seq_.fetch_add(1, std::memory_order_acq_rel);
                    e.wall_ms = wall_ms_now();
                    while (count_ > 0 && count_ == ring_.size())
                    {
                        evict_oldest_locked();
                    }
                    ring_[(head_ + count_) % ring_.size()] = std::move(e);
                    ++count_;
                    bytes_ += 64;
                }
                work_cv_.notify_one();
                return seq;
            }

        private:
            // Caller holds mutex_.
            void evict_oldest_locked() noexcept
            {
                Entry& oldest = ring_[head_];
                FreezeSignals::log_ring().mark(oldest.token, FreezeSignals::LogRing::kFailed);
                bytes_ -= (std::min)(bytes_, oldest.text.size() + oldest.key.size() + 64);
                oldest.text = std::string(); // frees here: a leaf allocator call, no Kaarne lock
                oldest.key = std::string();
                head_ = (head_ + 1) % ring_.size();
                --count_;
                dropped_.fetch_add(1, std::memory_order_relaxed);
            }

            void start() noexcept
            {
                if (started_flag_.load(std::memory_order_acquire))
                {
                    return;
                }
                try
                {
                    std::call_once(once_, [this] {
                        std::thread([this] { run(); }).detach();
                        started_flag_.store(true, std::memory_order_release);
                        std::atexit([] { (void)AsyncLog::flush(kExitDrainTimeout); });
                    });
                }
                catch (...)
                {
                    // No thread: lines stay queued (bounded) and are dropped
                    // oldest-first; the caller is never affected.
                }
            }

            // ---------------------------- logger thread ----------------------------
            struct Sink
            {
                std::string key;
                File log;
                File lock;
                std::filesystem::path log_path;
                std::filesystem::path kaarne_dir;
                bool managed = false; // under <kaarne>/logs/recent (presence lock, rotation, roll-up)
                std::uint64_t size = 0;
                std::optional<FileId> id;
                std::chrono::steady_clock::time_point last_check{};
            };

            enum class OpenResult
            {
                ok,
                busy,
                failed,
            };

            void close_sink() noexcept
            {
                sink_.log.close();
                sink_.lock.close();
                sink_.key.clear();
                sink_.managed = false;
                sink_.id.reset();
            }

            OpenResult open_sink(const std::string& key)
            {
                close_sink();
                const LogPathDetail::Resolution r = LogPathDetail::resolve(key);
                for (const auto& c : r.candidates)
                {
                    if (!LogPathDetail::prepare(c))
                    {
                        continue;
                    }
                    int err = 0;
                    File lock = File::open(LogPathDetail::writers_lock(c.kaarne_dir), Mode::lock_shared, err);
                    if (!lock.valid())
                    {
                        if (Platform::is_lock_busy_error(err))
                        {
                            return OpenResult::busy; // a roll-up holds this log right now: wait, never scatter
                        }
                        continue;
                    }
                    const std::filesystem::path path = LogPathDetail::recent_log(c.kaarne_dir);
                    File log = File::open(path, Mode::append, err);
                    if (!log.valid())
                    {
                        continue;
                    }
                    sink_.key = key;
                    sink_.lock = std::move(lock);
                    sink_.log = std::move(log);
                    sink_.log_path = path;
                    sink_.kaarne_dir = c.kaarne_dir;
                    sink_.managed = true;
                    sink_.size = sink_.log.size().value_or(0);
                    sink_.id = sink_.log.identity();
                    sink_.last_check = std::chrono::steady_clock::now();
                    return OpenResult::ok;
                }
                int err = 0;
                File log = File::open(r.last_resort, Mode::append, err);
                if (!log.valid())
                {
                    return OpenResult::failed;
                }
                sink_.key = key;
                sink_.log = std::move(log);
                sink_.log_path = r.last_resort;
                sink_.kaarne_dir = r.last_resort.parent_path();
                sink_.managed = false;
                sink_.size = 0;
                sink_.id.reset();
                sink_.last_check = std::chrono::steady_clock::now();
                return OpenResult::ok;
            }

            // Reopens just the live file (presence lock kept).
            void reopen_log() noexcept
            {
                sink_.log.close();
                int err = 0;
                sink_.log = File::open(sink_.log_path, Mode::append, err);
                sink_.size = sink_.log.size().value_or(0);
                sink_.id = sink_.log.identity();
                sink_.last_check = std::chrono::steady_clock::now();
            }

            // recent/server.log -> recent/server.<n>.log, n = one past the
            // highest existing. Re-checks the PATH's size first: a sibling
            // process may already have rolled it.
            void rotate() noexcept
            {
                try
                {
                    sink_.log.close();
                    std::error_code ec;
                    const auto on_disk = std::filesystem::file_size(sink_.log_path, ec);
                    if (!ec && on_disk >= roll_bytes_.load(std::memory_order_relaxed))
                    {
                        const std::filesystem::path dir = sink_.log_path.parent_path();
                        unsigned long long n = 0;
                        for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
                        {
                            const std::string name = entry.path().filename().string();
                            unsigned long long k = 0;
                            if (name.size() > 11 && name.rfind("server.", 0) == 0 && name.ends_with(".log")
                                && std::from_chars(name.data() + 7, name.data() + name.size() - 4, k).ptr == name.data() + name.size() - 4)
                            {
                                n = (std::max)(n, k);
                            }
                        }
                        for (int attempt = 0; attempt < 16; ++attempt)
                        {
                            ++n;
                            bool exists = false;
                            if (Platform::rename_no_replace(sink_.log_path, dir / ("server." + std::to_string(n) + ".log"), exists))
                            {
                                rotations_.fetch_add(1, std::memory_order_relaxed);
                                break;
                            }
                            if (!exists)
                            {
                                break;
                            }
                        }
                    }
                }
                catch (...)
                {
                }
                reopen_log();
            }

            // Identity + size, at most once per kCheckInterval, before a write.
            void periodic_check(bool force) noexcept
            {
                if (!sink_.managed)
                {
                    return;
                }
                const auto now = std::chrono::steady_clock::now();
                if (!force && now - sink_.last_check < kCheckInterval)
                {
                    return;
                }
                sink_.last_check = now;
                const std::optional<FileId> on_path = Platform::file_identity(sink_.log_path);
                if (!on_path || !sink_.id || *on_path != *sink_.id)
                {
                    reopen_log(); // rolled by a sibling, removed, or replaced
                }
                sink_.size = sink_.log.size().value_or(sink_.size);
                if (sink_.size >= roll_bytes_.load(std::memory_order_relaxed))
                {
                    rotate();
                }
            }

            [[nodiscard]] const char* stamp_for(std::int64_t wall_ms) noexcept
            {
                const std::int64_t secs = wall_ms / 1000;
                if (secs != stamp_secs_)
                {
                    stamp_secs_ = secs;
                    std::tm utc{};
                    if (Platform::utc_tm(static_cast<std::time_t>(secs), utc))
                    {
                        std::strftime(stamp_, sizeof(stamp_), "%Y-%m-%d %H:%M:%SZ", &utc);
                    }
                    else
                    {
                        std::snprintf(stamp_, sizeof(stamp_), "%s", "unknown-time");
                    }
                }
                return stamp_;
            }

            void format(std::string& out, const Entry& e)
            {
                out += '[';
                out += stamp_for(e.wall_ms);
                out += " pid=";
                out += std::to_string(pid_);
                out += " tid=";
                out += std::to_string(e.tid);
                out += "] ";
                for (const char c : e.text)
                {
                    if (Platform::kLogLinesUseCrlf && c == '\n')
                    {
                        out += '\r';
                    }
                    out += c;
                }
                if (Platform::kLogLinesUseCrlf)
                {
                    out += '\r';
                }
                out += '\n';
            }

            // One WriteFile of whole lines; on failure the file is reopened
            // and the same bytes tried once more.
            bool write_bytes(const std::string& bytes) noexcept
            {
                if (const Testing::WriteHook hook = hook_.load(std::memory_order_acquire); hook != nullptr)
                {
                    hook();
                }
                FreezeSignals::log_append().begin();
                bool ok = sink_.log.write(bytes.data(), bytes.size());
                if (!ok)
                {
                    reopen_log();
                    ok = sink_.log.write(bytes.data(), bytes.size());
                }
                FreezeSignals::log_append().end();
                if (ok)
                {
                    sink_.size += bytes.size();
                }
                return ok;
            }

            [[nodiscard]] OpenResult ensure_sink(const std::string& key)
            {
                if (sink_.log.valid() && sink_.key == key)
                {
                    return OpenResult::ok;
                }
                const auto give_up = std::chrono::steady_clock::now() + kBusyGiveUp;
                while (true)
                {
                    const OpenResult r = open_sink(key);
                    if (r != OpenResult::busy || std::chrono::steady_clock::now() >= give_up)
                    {
                        return r == OpenResult::busy ? OpenResult::failed : r;
                    }
                    std::this_thread::sleep_for(kBusyRetry);
                }
            }

            void finish(const Entry* begin, const Entry* end, bool ok) noexcept
            {
                std::uint64_t lines = 0;
                for (const Entry* e = begin; e != end; ++e)
                {
                    if (e->kind == Entry::kLine)
                    {
                        FreezeSignals::log_ring().mark(e->token, ok ? FreezeSignals::LogRing::kWritten : FreezeSignals::LogRing::kFailed);
                        ++lines;
                    }
                }
                (ok ? written_ : failed_).fetch_add(lines, std::memory_order_relaxed);
            }

            // Writes [begin, end) -- all kLine, all the same key.
            void write_run(const Entry* begin, const Entry* end)
            {
                if (ensure_sink(begin->key) != OpenResult::ok)
                {
                    finish(begin, end, false);
                    return;
                }
                periodic_check(false);
                std::string buffer;
                buffer.reserve((std::min)(kMaxWriteBytes, std::size_t{4096}));
                const Entry* chunk_begin = begin;
                for (const Entry* e = begin; e != end; ++e)
                {
                    format(buffer, *e);
                    const bool last = e + 1 == end;
                    if (buffer.size() >= kMaxWriteBytes || last)
                    {
                        const bool ok = write_bytes(buffer);
                        finish(chunk_begin, e + 1, ok);
                        buffer.clear();
                        chunk_begin = e + 1;
                        if (sink_.managed && sink_.size >= roll_bytes_.load(std::memory_order_relaxed))
                        {
                            periodic_check(true);
                        }
                    }
                }
            }

            // A line of the logger's own (reports, roll-up outcome).
            void write_own(const std::string& key, std::string text)
            {
                Entry e;
                e.wall_ms = wall_ms_now();
                e.tid = Platform::current_os_thread_id();
                e.text = std::move(text);
                e.key = key.empty() ? server_log_resolution_key() : key;
                write_run(&e, &e + 1);
            }

            void report(const std::string& key, bool force)
            {
                const auto now = std::chrono::steady_clock::now();
                if (!force && now - last_report_ < kReportInterval)
                {
                    return;
                }
                const auto window_s = std::chrono::duration_cast<std::chrono::seconds>(now - last_report_).count();
                last_report_ = now;
                const std::uint64_t dropped = dropped_.load(std::memory_order_relaxed);
                if (dropped > dropped_reported_)
                {
                    write_own(key, "log-dropped=" + std::to_string(dropped - dropped_reported_) + " window=" + std::to_string(window_s)
                                       + "s total=" + std::to_string(dropped) + " (server.log queue full: the oldest queued lines were dropped)");
                    dropped_reported_ = dropped;
                }
                HelperCounts counts;
                {
                    std::lock_guard<std::mutex> lock(helper_mutex_);
                    std::swap(counts, helpers_);
                }
                if (!counts.empty())
                {
                    std::string line = "helper-process lifecycle window=" + std::to_string(window_s) + "s spawn="
                        + std::to_string(counts.events[0]) + " spawn-env=" + std::to_string(counts.events[1]) + " pipe-closed="
                        + std::to_string(counts.events[2]) + " exited=" + std::to_string(counts.events[3]) + " labels=";
                    for (std::size_t k = 0; k < counts.labels.size(); ++k)
                    {
                        line += (k == 0 ? "" : ",") + counts.labels[k].first + ":" + std::to_string(counts.labels[k].second);
                    }
                    if (counts.other != 0)
                    {
                        line += std::string(counts.labels.empty() ? "" : ",") + "other:" + std::to_string(counts.other);
                    }
                    line += " (per-spawn lines are not logged for git/sccache helpers)";
                    write_own(key, std::move(line));
                }
            }

            // recent/* -> logs/<date>.log, only with the presence lock held
            // exclusively (no other Kaarne process holds this log).
            std::string rollup(const std::string& key)
            {
                const auto t0 = std::chrono::steady_clock::now();
                const LogPathDetail::Resolution r = LogPathDetail::resolve(key);
                std::filesystem::path kaarne_dir;
                for (const auto& c : r.candidates)
                {
                    if (LogPathDetail::prepare(c))
                    {
                        kaarne_dir = c.kaarne_dir;
                        break;
                    }
                }
                if (kaarne_dir.empty())
                {
                    return "log-rollup skipped reason=no-log-root";
                }
                std::string legacy;
                {
                    std::error_code ec;
                    const auto legacy_size = std::filesystem::file_size(kaarne_dir / "server.log", ec);
                    if (!ec)
                    {
                        legacy = " legacyServerLog=" + std::to_string(legacy_size) + "B(left-in-place)";
                    }
                }
                close_sink(); // our own shared hold must not count as "another process"
                int err = 0;
                File exclusive = File::open(LogPathDetail::writers_lock(kaarne_dir), Mode::lock_exclusive, err);
                if (!exclusive.valid())
                {
                    return std::string("log-rollup skipped reason=")
                        + (Platform::is_lock_busy_error(err) ? "another-kaarne-process-holds-the-log" : "lock-error=" + std::to_string(err)) + legacy;
                }

                // Oldest first: server.1.log, server.2.log, ..., then server.log.
                std::vector<std::pair<unsigned long long, std::filesystem::path>> files;
                std::error_code ec;
                const std::filesystem::path recent = LogPathDetail::recent_dir(kaarne_dir);
                for (const auto& entry : std::filesystem::directory_iterator(recent, ec))
                {
                    const std::string name = entry.path().filename().string();
                    if (name == "server.log")
                    {
                        files.emplace_back(~0ULL, entry.path());
                        continue;
                    }
                    unsigned long long k = 0;
                    if (name.size() > 11 && name.rfind("server.", 0) == 0 && name.ends_with(".log")
                        && std::from_chars(name.data() + 7, name.data() + name.size() - 4, k).ptr == name.data() + name.size() - 4)
                    {
                        files.emplace_back(k, entry.path());
                    }
                }
                std::sort(files.begin(), files.end());

                std::map<std::string, File> dated;
                std::map<std::string, std::uint64_t> dated_bytes;
                std::uint64_t total = 0;
                std::uint64_t lines = 0;
                std::size_t rolled = 0;
                std::size_t kept = 0;
                std::string failure;
                const std::filesystem::path logs = LogPathDetail::logs_dir(kaarne_dir);
                const auto append_dated = [&](const std::string& date, const std::string& bytes) -> bool {
                    auto it = dated.find(date);
                    if (it == dated.end())
                    {
                        int open_err = 0;
                        it = dated.emplace(date, File::open(logs / (date + ".log"), Mode::append, open_err)).first;
                    }
                    if (!it->second.write(bytes.data(), bytes.size()))
                    {
                        return false;
                    }
                    dated_bytes[date] += bytes.size();
                    return true;
                };
                for (const auto& [order, path] : files)
                {
                    (void)order;
                    int read_err = 0;
                    File in = File::open(path, Mode::read, read_err);
                    if (!in.valid())
                    {
                        failure = "open " + path.filename().string();
                        break;
                    }
                    std::string date = utc_date_now(); // only for lines before the file's first stamp (never in practice)
                    std::string carry;
                    std::string out;
                    std::vector<char> chunk(kRollupChunk);
                    bool ok = true;
                    bool eof = false;
                    while (ok && !eof)
                    {
                        const long long got = in.read(chunk.data(), chunk.size());
                        if (got < 0)
                        {
                            ok = false;
                            failure = "read " + path.filename().string();
                            break;
                        }
                        eof = got == 0;
                        carry.append(chunk.data(), static_cast<std::size_t>(got));
                        if (eof && !carry.empty() && carry.back() != '\n')
                        {
                            carry += '\n'; // a torn last line still ends its line
                        }
                        std::size_t at = 0;
                        while (true)
                        {
                            const std::size_t nl = carry.find('\n', at);
                            if (nl == std::string::npos)
                            {
                                break;
                            }
                            const std::string_view line(carry.data() + at, nl + 1 - at);
                            std::string line_day;
                            if (line_date(line, line_day) && line_day != date)
                            {
                                if (!out.empty() && !append_dated(date, out))
                                {
                                    ok = false;
                                    failure = "append " + date + ".log";
                                    break;
                                }
                                out.clear();
                                date = std::move(line_day);
                            }
                            out.append(line);
                            ++lines;
                            at = nl + 1;
                            if (out.size() >= kRollupChunk)
                            {
                                if (!append_dated(date, out))
                                {
                                    ok = false;
                                    failure = "append " + date + ".log";
                                    break;
                                }
                                out.clear();
                            }
                        }
                        carry.erase(0, at);
                    }
                    if (ok && !out.empty() && !append_dated(date, out))
                    {
                        ok = false;
                        failure = "append " + date + ".log";
                    }
                    in.close();
                    if (!ok)
                    {
                        break;
                    }
                    std::error_code size_ec;
                    total += std::filesystem::file_size(path, size_ec);
                    std::error_code rm_ec;
                    if (std::filesystem::remove(path, rm_ec))
                    {
                        ++rolled;
                    }
                    else
                    {
                        ++kept; // a reader held it without share-delete: its lines are now ALSO in the dated log
                    }
                }
                dated.clear();
                exclusive.close();

                std::string line = "log-rollup files=" + std::to_string(rolled) + " bytes=" + std::to_string(total) + " lines="
                    + std::to_string(lines) + " dated=";
                bool first = true;
                for (const auto& [date, bytes] : dated_bytes)
                {
                    line += (first ? "" : ",") + date + ":" + std::to_string(bytes);
                    first = false;
                }
                if (first)
                {
                    line += "none";
                }
                if (kept != 0)
                {
                    line += " notRemoved=" + std::to_string(kept);
                }
                if (!failure.empty())
                {
                    line += " stopped=\"" + failure + "\" (the remaining recent/ files stay for the next startup)";
                }
                line += " ms=" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count())
                    + " into=" + logs.string() + legacy;
                return line;
            }

            void run_command(const Entry& e)
            {
                if (e.kind == Entry::kRollup)
                {
                    std::string outcome;
                    try
                    {
                        outcome = rollup(e.key);
                    }
                    catch (...)
                    {
                        outcome = "log-rollup failed reason=exception";
                    }
                    write_own(e.key, outcome);
                    std::lock_guard<std::mutex> lock(rollup_mutex_);
                    rollup_seq_ = e.seq;
                    rollup_text_ = std::move(outcome);
                }
                else if (e.kind == Entry::kReport)
                {
                    report(e.key, true);
                }
            }

            void publish_done(std::uint64_t seq) noexcept
            {
                {
                    std::lock_guard<std::mutex> lock(done_mutex_);
                    done_seq_.store(seq, std::memory_order_release);
                }
                done_cv_.notify_all();
            }

            void run() noexcept
            {
                logger_tid_.store(Platform::current_os_thread_id(), std::memory_order_release);
                last_report_ = std::chrono::steady_clock::now();
                std::vector<Entry> batch;
                try
                {
                    batch.reserve(ring_.size());
                }
                catch (...)
                {
                }
                while (true)
                {
                    batch.clear();
                    {
                        std::unique_lock<std::mutex> lock(mutex_);
                        work_cv_.wait_for(lock, kCheckInterval, [this] { return count_ > 0; });
                        while (count_ > 0)
                        {
                            batch.push_back(std::move(ring_[head_])); // reserved: no allocation under the lock
                            head_ = (head_ + 1) % ring_.size();
                            --count_;
                        }
                        bytes_ = 0;
                    }
                    try
                    {
                        std::size_t i = 0;
                        while (i < batch.size())
                        {
                            if (batch[i].kind != Entry::kLine)
                            {
                                run_command(batch[i]);
                                ++i;
                                continue;
                            }
                            std::size_t j = i + 1;
                            while (j < batch.size() && batch[j].kind == Entry::kLine && batch[j].key == batch[i].key)
                            {
                                ++j;
                            }
                            write_run(batch.data() + i, batch.data() + j);
                            i = j;
                        }
                        report(sink_.key, false);
                    }
                    catch (...)
                    {
                        // An allocation failed mid-batch: whatever was not
                        // marked stays "pending" in the freeze ring; the
                        // queue itself is intact.
                    }
                    if (!batch.empty())
                    {
                        publish_done(batch.back().seq);
                    }
                }
            }

            // ---- shared state (callers <-> logger), all under mutex_ ----
            std::mutex mutex_;
            std::condition_variable work_cv_;
            std::vector<Entry> ring_;
            std::size_t head_ = 0;
            std::size_t count_ = 0;
            std::size_t bytes_ = 0;
            std::atomic<std::uint64_t> next_seq_{1}; // assigned under mutex_ (queue order), read lock-free by flush()

            std::mutex done_mutex_;
            std::condition_variable done_cv_;
            std::atomic<std::uint64_t> done_seq_{0};

            std::once_flag once_;
            std::atomic<bool> started_flag_{false};
            std::atomic<std::uint32_t> logger_tid_{0};
            std::atomic<Testing::WriteHook> hook_{nullptr};
            std::atomic<std::uint64_t> roll_bytes_{kRollBytes};

            std::atomic<std::uint64_t> enqueued_{0};
            std::atomic<std::uint64_t> written_{0};
            std::atomic<std::uint64_t> dropped_{0};
            std::atomic<std::uint64_t> failed_{0};
            std::atomic<std::uint64_t> rotations_{0};

            std::mutex helper_mutex_;
            HelperCounts helpers_;

            std::mutex rollup_mutex_;
            std::uint64_t rollup_seq_ = 0;
            std::string rollup_text_;

            // ---- logger thread only ----
            const std::uint32_t pid_;
            Sink sink_;
            std::int64_t stamp_secs_ = -1;
            char stamp_[32] = "unknown-time";
            std::chrono::steady_clock::time_point last_report_{};
            std::uint64_t dropped_reported_ = 0;
        };

        // Leaked on purpose: usable from any thread for the whole process
        // lifetime, including static destruction and crash handlers.
        Logger& logger()
        {
            static Logger* const instance = new Logger();
            return *instance;
        }
    } // namespace

    void enqueue(std::string_view line, std::string resolution_key) noexcept
    {
        if (const auto nul = line.find('\0'); nul != std::string_view::npos)
        {
            line = line.substr(0, nul);
        }
        // The line enters the trap's lock-free
        // ring first, "pending" until the logger thread's write returns.
        const std::uint64_t token = FreezeSignals::log_ring().append(line);
        try
        {
            Entry e;
            e.token = token;
            e.tid = Platform::current_os_thread_id();
            e.text.assign(line);
            e.key = std::move(resolution_key);
            logger().enqueue(std::move(e));
        }
        catch (...)
        {
            FreezeSignals::log_ring().mark(token, FreezeSignals::LogRing::kFailed);
        }
    }

    bool flush(std::chrono::milliseconds timeout) noexcept
    {
        try
        {
            return logger().flush(timeout);
        }
        catch (...)
        {
            return false;
        }
    }

    Stats stats() noexcept
    {
        return logger().stats();
    }

    std::string heartbeat_fields()
    {
        static std::mutex mutex;
        static std::uint64_t last_written = 0;
        static auto last_at = std::chrono::steady_clock::now();
        const Stats s = stats();
        std::lock_guard<std::mutex> lock(mutex);
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - last_at).count();
        const double rate = seconds > 0 ? static_cast<double>(s.written - last_written) / seconds : 0.0;
        last_written = s.written;
        last_at = now;
        char buf[96] = {};
        std::snprintf(buf, sizeof(buf), " log_lines_per_s=%.2f log_dropped=%llu", rate, static_cast<unsigned long long>(s.dropped));
        return buf;
    }

    void count_helper_lifecycle(HelperEvent event, std::string_view label) noexcept
    {
        logger().count_helper(event, label);
    }

    void request_startup_rollup() noexcept
    {
        try
        {
            (void)logger().enqueue_command(Entry::kRollup);
        }
        catch (...)
        {
        }
    }

    namespace Testing
    {
        void set_write_hook(WriteHook hook) noexcept
        {
            logger().set_hook(hook);
        }

        void set_roll_bytes(std::uint64_t bytes) noexcept
        {
            logger().set_roll_bytes(bytes);
        }

        void emit_reports_now() noexcept
        {
            try
            {
                (void)logger().enqueue_command(Entry::kReport);
            }
            catch (...)
            {
            }
        }

        std::optional<std::string> rollup_now(std::chrono::milliseconds timeout)
        {
            const std::uint64_t seq = logger().enqueue_command(Entry::kRollup);
            if (!logger().wait_done(seq, timeout))
            {
                return std::nullopt;
            }
            return logger().rollup_result(seq);
        }

        std::uint32_t logger_os_thread_id() noexcept
        {
            return logger().logger_tid();
        }
    } // namespace Testing
} // namespace kaarne::AsyncLog
