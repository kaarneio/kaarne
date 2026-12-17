// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/BuildJobRegistry.hpp"
#include "kaarne/BuildProfile/DaemonBanner.hpp"
#include "kaarne/Platform/Time.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/LogPath.hpp" // reclaim decisions go to the shared server.log
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Utf8Path.hpp"

#include "kaarne/Platform/ProcessTable.hpp" // pids, images, liveness, identity

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h> // CreateFileW -- the gate files' shared-delete reads and exclusive creates
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cerrno>
#include <ctime>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace kaarne::Orchestrator
{
    BuildJobRegistry& BuildJobRegistry::instance()
    {
        static BuildJobRegistry registry;
        return registry;
    }

    std::shared_ptr<BuildJobRegistry::Entry> BuildJobRegistry::register_job(const std::string& job_id, AgentProcess* process)
    {
        auto entry = std::make_shared<Entry>();
        entry->process = process;
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        jobs_[job_id] = entry;
        return entry;
    }

    std::shared_ptr<BuildJobRegistry::Entry> BuildJobRegistry::register_multi_step_job(const std::string& job_id)
    {
        auto entry = std::make_shared<Entry>();
        entry->spans_steps = true;
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        jobs_[job_id] = entry;
        return entry;
    }

    bool BuildJobRegistry::attach_process(const std::shared_ptr<Entry>& entry, AgentProcess* process)
    {
        std::lock_guard<std::mutex> entry_lock(entry->mutex);
        if (entry->closed || entry->cancel_requested.load())
        {
            return false; // a cancel landed between steps: never run this step
        }
        entry->process = process;
        return true;
    }

    void BuildJobRegistry::detach_process(const std::shared_ptr<Entry>& entry)
    {
        std::lock_guard<std::mutex> entry_lock(entry->mutex);
        entry->process = nullptr;
    }

    void BuildJobRegistry::set_job_phase(const std::string& job_id, JobPhaseState state)
    {
        std::lock_guard<std::mutex> lock(phases_mutex_);
        phases_[job_id] = std::move(state);
    }

    void BuildJobRegistry::clear_job_phase(const std::string& job_id)
    {
        {
            std::lock_guard<std::mutex> lock(phases_mutex_);
            phases_.erase(job_id);
        }
        std::lock_guard<std::mutex> lock(case_progress_mutex_);
        case_progress_.erase(job_id);
    }

    // ------------------------------------------------------------------
    // See the
    // header. The counter line is `[<n>/<total>] <name>`; the phase banner
    // is `Kaarne: GATE-SLICES phase K/2 "<name>" ...` (ToolsBuild.cpp).
    // ------------------------------------------------------------------
    namespace
    {
        // One line, without its newline. Returns true when it was a counter.
        bool parse_counter_line(std::string_view line, int& done, int& total)
        {
            if (line.size() < 5 || line.front() != '[')
            {
                return false;
            }
            std::size_t i = 1;
            long long n = 0;
            std::size_t digits = 0;
            while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i])) && digits < 9)
            {
                n = n * 10 + (line[i] - '0');
                ++i;
                ++digits;
            }
            if (digits == 0 || i >= line.size() || line[i] != '/')
            {
                return false;
            }
            ++i;
            long long t = 0;
            digits = 0;
            while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i])) && digits < 9)
            {
                t = t * 10 + (line[i] - '0');
                ++i;
                ++digits;
            }
            if (digits == 0 || i >= line.size() || line[i] != ']' || t <= 0 || n <= 0 || n > t)
            {
                return false;
            }
            done = static_cast<int>(n);
            total = static_cast<int>(t);
            return true;
        }
    } // namespace

    void scan_case_progress(std::string_view text, CaseProgress& progress)
    {
        constexpr std::string_view kHead = "GATE-SLICES phase "; // after either banner prefix (DaemonBanner.hpp)
        while (!text.empty())
        {
            const auto newline = text.find('\n');
            std::string_view line = newline == std::string_view::npos ? text : text.substr(0, newline);
            text = newline == std::string_view::npos ? std::string_view{} : text.substr(newline + 1);
            if (!line.empty() && line.back() == '\r')
            {
                line.remove_suffix(1);
            }
            if (const auto body = kaarne::Build::daemon_banner_body(line); body && body->starts_with(kHead))
            {
                const auto open = body->find('"', kHead.size());
                const auto close = open == std::string_view::npos ? open : body->find('"', open + 1);
                if (close != std::string_view::npos)
                {
                    progress.phase = std::string(body->substr(open + 1, close - open - 1));
                    progress.has_counter = false;
                    progress.done = 0;
                    progress.total = 0;
                }
                continue;
            }
            int done = 0;
            int total = 0;
            if (parse_counter_line(line, done, total))
            {
                progress.has_counter = true;
                progress.done = done;
                progress.total = total;
            }
        }
    }

    std::optional<int> case_phase_eta_sec(std::optional<double> per_case_sec, int total, int done)
    {
        if (!per_case_sec.has_value() || total <= 0 || *per_case_sec < 0.0)
        {
            return std::nullopt;
        }
        // `done` cases have STARTED (the counter prints at test_case_start),
        // so the running one still counts as remaining: total - done + 1.
        const int remaining = std::max(0, total - done + 1);
        return static_cast<int>(*per_case_sec * remaining + 0.5);
    }

    std::optional<double> median_of(std::vector<double> values)
    {
        if (values.empty())
        {
            return std::nullopt;
        }
        std::sort(values.begin(), values.end());
        return values[values.size() / 2];
    }

    CaseProgress BuildJobRegistry::poll_case_progress(const std::string& job_id, const std::filesystem::path& log_path)
    {
        // Largest slice one call reads: a burst bigger than this only keeps
        // its newest kWindow bytes (line-aligned), never the whole file.
        constexpr std::uint64_t kWindow = 256 * 1024;
        CaseProgressCursor cursor;
        {
            std::lock_guard<std::mutex> lock(case_progress_mutex_);
            if (auto it = case_progress_.find(job_id); it != case_progress_.end())
            {
                cursor = it->second;
            }
        }
        std::error_code ec;
        const std::uint64_t size = std::filesystem::file_size(log_path, ec);
        if (ec)
        {
            return cursor.progress;
        }
        if (size < cursor.offset)
        {
            cursor = CaseProgressCursor{}; // truncated/replaced log: start over
        }
        if (size > cursor.offset)
        {
            std::uint64_t from = cursor.offset;
            bool skip_partial_first = false;
            if (size - from > kWindow)
            {
                from = size - kWindow;
                skip_partial_first = true;
            }
            std::ifstream file(log_path, std::ios::binary);
            if (file.is_open())
            {
                file.seekg(static_cast<std::streamoff>(from));
                std::string chunk(static_cast<std::size_t>(size - from), '\0');
                file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                chunk.resize(static_cast<std::size_t>(std::max<std::streamsize>(0, file.gcount())));
                // Only complete lines: a trailing partial line waits for the
                // next tick (the offset stops before it).
                const auto last_newline = chunk.rfind('\n');
                std::string_view complete = last_newline == std::string::npos ? std::string_view{} : std::string_view(chunk).substr(0, last_newline + 1);
                std::uint64_t consumed = complete.size();
                if (skip_partial_first)
                {
                    const auto first_newline = complete.find('\n');
                    complete = first_newline == std::string_view::npos ? std::string_view{} : complete.substr(first_newline + 1);
                }
                scan_case_progress(complete, cursor.progress);
                cursor.offset = from + consumed;
            }
        }
        {
            std::lock_guard<std::mutex> lock(case_progress_mutex_);
            // Bounded map: only jobs that are polled get an entry, and a
            // phased job's clear_job_phase drops its own; anything else
            // (a whole-suite job) is dropped oldest-arbitrary past 32.
            if (case_progress_.size() >= 32 && !case_progress_.contains(job_id))
            {
                case_progress_.erase(case_progress_.begin());
            }
            auto& stored = case_progress_[job_id];
            if (cursor.offset >= stored.offset)
            {
                stored = cursor;
            }
        }
        return cursor.progress;
    }

    std::optional<BuildJobRegistry::JobPhaseState> BuildJobRegistry::job_phase(const std::string& job_id)
    {
        std::lock_guard<std::mutex> lock(phases_mutex_);
        if (auto it = phases_.find(job_id); it != phases_.end())
        {
            return it->second;
        }
        return std::nullopt;
    }

    void BuildJobRegistry::unregister_job(const std::string& job_id, const std::shared_ptr<Entry>& entry)
    {
        if (entry)
        {
            // See Entry::mutex's own header comment (BuildJobRegistry.hpp)
            // for why this MUST happen before the map erase below, and
            // before the caller's own AgentProcess is destroyed — this is
            // what makes a concurrent cancel_if_present() call race-free
            // against this teardown.
            std::lock_guard<std::mutex> entry_lock(entry->mutex);
            entry->process = nullptr;
            entry->closed = true;
        }
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        // Only erase OUR entry: a phased job's per-step inner registration
        // never shares a job_id with its own outer one (it has none), but a
        // map slot is never assumed to still hold `entry`.
        if (auto it = jobs_.find(job_id); it != jobs_.end() && (!entry || it->second == entry))
        {
            jobs_.erase(it);
        }
    }

    bool BuildJobRegistry::has_job(const std::string& job_id)
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        return jobs_.contains(job_id);
    }

    bool BuildJobRegistry::has_live_process(const std::string& job_id)
    {
        std::shared_ptr<Entry> entry;
        {
            std::lock_guard<std::mutex> lock(jobs_mutex_);
            auto it = jobs_.find(job_id);
            if (it == jobs_.end())
            {
                return false;
            }
            entry = it->second;
        }
        std::lock_guard<std::mutex> entry_lock(entry->mutex);
        return entry->process != nullptr;
    }

    bool BuildJobRegistry::cancel_if_present(const std::string& job_id, std::string_view reason)
    {
        std::shared_ptr<Entry> entry;
        {
            std::lock_guard<std::mutex> lock(jobs_mutex_);
            auto it = jobs_.find(job_id);
            if (it == jobs_.end())
            {
                return false;
            }
            entry = it->second;
        }

        // Released the map mutex above before touching the entry itself —
        // process->kill() (below) can take real wall-clock time (settle
        // budget + up to its own 15s deadline, ProcessSupervisor.hpp), and
        // holding the WHOLE registry's map mutex for that long would block
        // every other job's register_job/unregister_job/cancel_if_present
        // call for no reason — this entry's own mutex is the only thing
        // that needs to be held for the kill() call itself.
        std::lock_guard<std::mutex> entry_lock(entry->mutex);
        if (entry->process == nullptr && (!entry->spans_steps || entry->closed))
        {
            // Already torn down (unregister_job won this race) — nothing
            // left to cancel through THIS process's own live handle. The
            // caller's own Storage-side pid+image fallback is what handles
            // this from here.
            return false;
        }
        if (!entry->cancel_requested.load())
        {
            // First cancel only, and BEFORE the flag flips
            // (Entry::cancel_reason's own comment).
            entry->cancel_reason = std::string(reason);
        }
        entry->cancel_requested.store(true);
        if (entry->process != nullptr)
        {
            entry->process->kill();
        }
        // else: a phased job between steps -- the flag alone
        // stops it: attach_process refuses the next step, and its lock wait
        // polls the flag.
        return true;
    }

    void BuildJobRegistry::track_thread(std::jthread thread)
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        job_threads_.push_back(std::move(thread));
    }

    void BuildJobRegistry::join_all_threads()
    {
        // While draining, every gate waiter (present, or one a
        // job thread registers mid-sweep) abandons its wait immediately, so
        // a job queued behind a manual gate never holds this join for the
        // manual gate's whole duration. Its row stays 'queued' --
        // reconcile_queued_build_jobs_at_startup re-enqueues it next start.
        draining_.store(true);
        cancel_all_gate_waiters();
        std::vector<std::jthread> threads;
        {
            std::lock_guard<std::mutex> lock(threads_mutex_);
            threads = std::move(job_threads_);
            job_threads_.clear();
        }
        for (auto& thread : threads)
        {
            if (thread.joinable())
            {
                thread.join();
            }
        }
        draining_.store(false);
    }

    std::shared_ptr<BuildJobRegistry::GateWaiter> BuildJobRegistry::register_gate_waiter(const std::string& job_id)
    {
        auto waiter = std::make_shared<GateWaiter>();
        if (draining_.load())
        {
            waiter->cancelled = true;
        }
        std::lock_guard<std::mutex> lock(gate_waiters_mutex_);
        gate_waiters_[job_id] = waiter;
        return waiter;
    }

    void BuildJobRegistry::unregister_gate_waiter(const std::string& job_id, const std::shared_ptr<GateWaiter>& waiter)
    {
        std::lock_guard<std::mutex> lock(gate_waiters_mutex_);
        auto it = gate_waiters_.find(job_id);
        if (it != gate_waiters_.end() && it->second == waiter)
        {
            gate_waiters_.erase(it);
        }
    }

    bool BuildJobRegistry::cancel_gate_waiter(const std::string& job_id)
    {
        std::shared_ptr<GateWaiter> waiter;
        {
            std::lock_guard<std::mutex> lock(gate_waiters_mutex_);
            auto it = gate_waiters_.find(job_id);
            if (it == gate_waiters_.end())
            {
                return false;
            }
            waiter = it->second;
        }
        bool cancelled_now = false;
        {
            std::lock_guard<std::mutex> lock(waiter->mutex);
            if (!waiter->committed && !waiter->cancelled)
            {
                waiter->cancelled = true;
                cancelled_now = true;
            }
        }
        waiter->cv.notify_all();
        return cancelled_now;
    }

    bool BuildJobRegistry::wait_gate_tick(const std::shared_ptr<GateWaiter>& waiter, std::chrono::milliseconds interval)
    {
        std::unique_lock<std::mutex> lock(waiter->mutex);
        waiter->cv.wait_for(lock, interval, [&] { return waiter->cancelled || draining_.load(); });
        return !waiter->cancelled && !draining_.load();
    }

    bool BuildJobRegistry::commit_gate_waiter(const std::shared_ptr<GateWaiter>& waiter)
    {
        std::lock_guard<std::mutex> lock(waiter->mutex);
        if (waiter->cancelled || draining_.load())
        {
            return false;
        }
        waiter->committed = true;
        return true;
    }

    std::chrono::milliseconds BuildJobRegistry::gate_lock_poll_interval() const
    {
        const long long configured = gate_poll_interval_ms_.load();
        return configured > 0 ? std::chrono::milliseconds(configured) : std::chrono::milliseconds(5000);
    }

    void BuildJobRegistry::set_gate_lock_poll_interval_for_test(std::chrono::milliseconds interval)
    {
        gate_poll_interval_ms_.store(interval.count());
    }

    void BuildJobRegistry::cancel_all_gate_waiters()
    {
        std::vector<std::shared_ptr<GateWaiter>> waiters;
        {
            std::lock_guard<std::mutex> lock(gate_waiters_mutex_);
            waiters.reserve(gate_waiters_.size());
            for (const auto& [id, waiter] : gate_waiters_)
            {
                waiters.push_back(waiter);
            }
        }
        for (const auto& waiter : waiters)
        {
            {
                std::lock_guard<std::mutex> lock(waiter->mutex);
                if (!waiter->committed)
                {
                    waiter->cancelled = true;
                }
            }
            waiter->cv.notify_all();
        }
    }

    void BuildJobRegistry::cancel_all()
    {
        cancel_all_gate_waiters();

        std::vector<std::string> job_ids;
        {
            std::lock_guard<std::mutex> lock(jobs_mutex_);
            job_ids.reserve(jobs_.size());
            for (const auto& [id, entry] : jobs_)
            {
                job_ids.push_back(id);
            }
        }
        for (const auto& id : job_ids)
        {
            (void)cancel_if_present(id);
        }
    }

    // ======================================================================
    // The gate-lock
    // directory protocol. See the header's own section comment.
    // ======================================================================

    namespace
    {
        [[nodiscard]] std::string trim_copy(std::string text)
        {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
            {
                return {};
            }
            const auto last = text.find_last_not_of(" \t\r\n");
            return text.substr(first, last - first + 1);
        }

        // Every read of a gate file (owner.txt,
        // a ticket) shares DELETE access on Windows, so a reader never makes
        // the owner's own removal fail with a sharing violation (a
        // plain std::ifstream reader leaked a released ticket -- a live
        // process's leaked ticket would block the queue for good). nullopt =
        // missing/unreadable. Capped at 64 KiB (these files are one line).
        [[nodiscard]] std::optional<std::string> read_gate_file_shared(const std::filesystem::path& path)
        {
#ifdef _WIN32
            HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                return std::nullopt;
            }
            std::string out;
            char buffer[4096];
            DWORD read = 0;
            while (out.size() < 64 * 1024 && ReadFile(handle, buffer, sizeof(buffer), &read, nullptr) && read > 0)
            {
                out.append(buffer, read);
            }
            CloseHandle(handle);
            return out;
#else
            std::ifstream in(path, std::ios::binary);
            if (!in.is_open())
            {
                return std::nullopt;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            return buffer.str();
#endif
        }

        [[nodiscard]] std::string lowercase_ascii_copy(std::string text)
        {
            for (char& c : text)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return text;
        }

        struct ProcessSnapshot
        {
            bool ok = false;
            std::unordered_set<long long> pids;
            std::unordered_set<std::string> images_lower; // file name only, ASCII-lowercased
        };

        // ONE read-only snapshot answers both halves of the stale rule.
        // `ok=false` (the snapshot itself failed) makes the caller treat
        // the lock as live -- never a reason to remove anything.
        //
        // Platform::snapshot_processes (Windows: the same
        // Toolhelp walk; POSIX: /proc). Without an image
        // enumeration POSIX would have to assume the test image is ALWAYS
        // running, and a stale lock would never be reclaimed there.
        [[nodiscard]] ProcessSnapshot take_process_snapshot()
        {
            ProcessSnapshot out;
            for (const auto& process : Platform::snapshot_processes(/*details=*/false))
            {
                out.pids.insert(process.pid);
                out.images_lower.insert(image_rule_key(process.image));
            }
            out.ok = !out.pids.empty(); // a process table always lists at least this process
            return out;
        }

        [[nodiscard]] bool pid_is_live(const ProcessSnapshot& snapshot, long long pid)
        {
            return snapshot.pids.contains(pid);
        }

        [[nodiscard]] bool image_is_running(const ProcessSnapshot& snapshot, std::string_view image)
        {
            return snapshot.images_lower.contains(image_rule_key(image));
        }
    } // namespace

    // An image file name's match key: ASCII lower case, a trailing ".exe"
    // dropped -- so the rule's one name ("kaarne_tests.exe") also finds the
    // POSIX binary ("kaarne_tests"), and "ninja.exe" finds POSIX "ninja".
    // On Windows every image carries ".exe", so nothing changes there.
    // Only the new name is a test binary; the old
    // spelling is no longer folded onto it.
    // Public so every name comparison (the stale rule above, ToolsBuild's
    // etiquette/foreign-load census) keys both sides the same way.
    std::string image_rule_key(std::string_view image)
    {
        std::string name = lowercase_ascii_copy(kaarne::utf8_string(kaarne::path_from_utf8(image).filename()));
        if (name.size() > 4 && name.ends_with(".exe"))
        {
            name.resize(name.size() - 4);
        }
        return name;
    }

    bool image_matches_rule_name(std::string_view image, std::string_view rule_image)
    {
        return image_rule_key(image) == image_rule_key(rule_image);
    }

    namespace
    {
        std::mutex& gate_lock_test_image_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        std::string& gate_lock_test_image_override()
        {
            static std::string name;
            return name;
        }
    } // namespace

    std::string gate_lock_test_image_name()
    {
        std::lock_guard<std::mutex> lock(gate_lock_test_image_mutex());
        const std::string& name = gate_lock_test_image_override();
        return name.empty() ? std::string(kGateLockTestImageName) : name;
    }

    void set_gate_lock_test_image_name_for_test(std::string name)
    {
        std::lock_guard<std::mutex> lock(gate_lock_test_image_mutex());
        gate_lock_test_image_override() = std::move(name);
    }

    long long current_process_pid()
    {
        return Platform::current_pid();
    }

    std::unordered_map<long long, std::string> BuildJobRegistry::map_test_process_pids_to_job_ids(std::string_view test_image)
    {
        std::unordered_map<std::string, std::shared_ptr<Entry>> jobs_snapshot;
        {
            std::lock_guard<std::mutex> lock(jobs_mutex_);
            jobs_snapshot = jobs_;
        }
        std::unordered_map<long long, std::string> out;
        for (const auto& [job_id, entry] : jobs_snapshot)
        {
            std::lock_guard<std::mutex> entry_lock(entry->mutex);
            if (entry->process == nullptr)
            {
                continue;
            }
            // job_members() takes AgentProcess's OWN internal job mutex
            // (ProcessSupervisor.hpp's own header comment: "safe to call
            // from any thread") -- a completely different lock from
            // `entry->mutex` held here, which only ever guards the
            // `process` pointer's own lifetime (Entry's own header
            // comment). No new lock-ordering hazard: cancel_if_present
            // already holds this SAME entry->mutex across its own
            // process->kill() call, which can run far longer than this.
            for (const auto& member : entry->process->job_members())
            {
                if (image_matches_rule_name(member.image, test_image))
                {
                    out[member.pid] = job_id;
                }
            }
        }
        return out;
    }

    std::string format_daemon_gate_lock_owner(const std::string& job_id, const std::string& session_id, long long pid, std::string_view phase)
    {
        const std::time_t now = std::time(nullptr);
        std::tm utc{};
        Platform::utc_tm(now, utc);
        char stamp[32] = {};
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
        return daemon_gate_lock_owner_marker(job_id) + "session " + (session_id.empty() ? std::string("-") : session_id) + " " + stamp +
            " pid=" + std::to_string(pid) + " winpid=" + std::to_string(pid) + (phase.empty() ? std::string() : " phase=" + std::string(phase));
    }

    std::string daemon_gate_lock_owner_marker(const std::string& job_id)
    {
        return "daemon job " + job_id + " ";
    }

    bool is_daemon_gate_lock_owner(std::string_view owner)
    {
        return owner.starts_with("daemon job ");
    }

    std::optional<std::string> read_gate_lock_owner(const std::filesystem::path& dir)
    {
        // shared-delete read -- a head re-checks this every 0.5 s,
        // and must never make a holder's own `rm -rf` fail.
        const auto content = read_gate_file_shared(dir / std::string(kGateLockOwnerFileName));
        if (!content)
        {
            return std::nullopt;
        }
        return trim_copy(*content);
    }

    namespace
    {
        // The LAST "<key><digits>" token in `owner` that starts a word (at
        // index 0 or right after whitespace), so "pid=" never matches the
        // tail of "winpid=".
        [[nodiscard]] std::optional<long long> parse_owner_numeric_field(std::string_view owner, std::string_view key)
        {
            std::optional<long long> found;
            std::size_t from = 0;
            while (from <= owner.size())
            {
                const auto pos = owner.find(key, from);
                if (pos == std::string_view::npos)
                {
                    break;
                }
                from = pos + 1;
                if (pos != 0 && !std::isspace(static_cast<unsigned char>(owner[pos - 1])))
                {
                    continue;
                }
                std::size_t i = pos + key.size();
                long long value = 0;
                std::size_t digits = 0;
                while (i < owner.size() && owner[i] >= '0' && owner[i] <= '9' && digits < 18)
                {
                    value = value * 10 + (owner[i] - '0');
                    ++i;
                    ++digits;
                }
                if (digits > 0 && value > 0)
                {
                    found = value;
                }
            }
            return found;
        }
    } // namespace

    std::optional<long long> parse_gate_lock_owner_pid(std::string_view owner)
    {
        return parse_owner_numeric_field(owner, "pid=");
    }

    std::optional<long long> parse_gate_lock_owner_winpid(std::string_view owner)
    {
        return parse_owner_numeric_field(owner, "winpid=");
    }

    std::optional<long long> resolve_gate_lock_owner_os_pid(std::string_view owner)
    {
        if (auto winpid = parse_gate_lock_owner_winpid(owner))
        {
            return winpid;
        }
#ifdef _WIN32
        if (!is_daemon_gate_lock_owner(owner))
        {
            return std::nullopt; // a bare manual pid=$$: an MSYS pid -- UNKNOWN
        }
#endif
        return parse_gate_lock_owner_pid(owner);
    }

    bool write_gate_lock_owner(const std::filesystem::path& dir, const std::string& owner_text)
    {
        const std::filesystem::path final_path = dir / std::string(kGateLockOwnerFileName);
        const std::filesystem::path tmp_path = dir / (std::string(kGateLockOwnerFileName) + ".tmp");
        {
            std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
            if (!out.is_open())
            {
                return false;
            }
            out << owner_text << "\n";
            if (!out)
            {
                return false;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp_path, final_path, ec);
        if (ec)
        {
            std::error_code remove_ec;
            std::filesystem::remove(tmp_path, remove_ec);
            return false;
        }
        return true;
    }

    bool try_create_gate_lock(const std::filesystem::path& dir, const std::string& owner_text)
    {
        std::error_code ec;
        if (dir.has_parent_path())
        {
            std::filesystem::create_directories(dir.parent_path(), ec);
            ec.clear();
        }
        // THE atomic step: create_directory returns true only for the one
        // caller that actually created it (CreateDirectoryW/mkdir, which
        // fail with "already exists" for every other contender).
        if (!std::filesystem::create_directory(dir, ec) || ec)
        {
            return false;
        }
        (void)write_gate_lock_owner(dir, owner_text);
        return true;
    }

    bool release_gate_lock_if_owned(const std::filesystem::path& dir, const std::string& job_id)
    {
        const auto owner = read_gate_lock_owner(dir);
        if (!owner || owner->find(daemon_gate_lock_owner_marker(job_id)) == std::string::npos)
        {
            return false;
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        return !ec;
    }

    std::string gate_lock_stale_check_label(GateLockStaleCheck check)
    {
        switch (check)
        {
        case GateLockStaleCheck::Absent:
            return "absent";
        case GateLockStaleCheck::NoOwnerRecord:
            return "no-owner-record";
        case GateLockStaleCheck::OwnerAlive:
            return "owner-alive";
        case GateLockStaleCheck::TestImageRunning:
            return "test-image-running";
        case GateLockStaleCheck::Reclaimed:
            return "reclaimed";
        case GateLockStaleCheck::RemoveFailed:
            return "remove-failed";
        case GateLockStaleCheck::UnresolvedOwnerRecent:
            return "unresolved-owner-recent";
        }
        return "unknown";
    }

    namespace
    {
        std::mutex& gate_lock_decision_log_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        // dir -> "<label>|<owner>" last written for it by this process.
        std::unordered_map<std::string, std::string>& gate_lock_decision_log_last()
        {
            static std::unordered_map<std::string, std::string> last;
            return last;
        }

        // The audit trail of every reclaim decision, with
        // the owner line it was judged on, in the shared server.log (the
        // same file ProcessSupervisor's kill-tree lines go to). A waiting job
        // re-checks every 5 s, so an unchanged (decision, owner) for the same
        // dir is written once per process, not once per poll; Reclaimed and
        // RemoveFailed are events and are always written.
        void log_gate_lock_decision(
            const std::filesystem::path& dir, GateLockStaleCheck decision, const std::string& owner, std::optional<long long> resolved_pid,
            std::optional<long long> age_sec, std::string_view test_image)
        {
            const std::string label = gate_lock_stale_check_label(decision);
            const std::string dir_text = kaarne::utf8_string(dir);
            const bool event = decision == GateLockStaleCheck::Reclaimed || decision == GateLockStaleCheck::RemoveFailed;
            {
                std::lock_guard<std::mutex> lock(gate_lock_decision_log_mutex());
                auto& last = gate_lock_decision_log_last();
                const std::string key = label + "|" + owner;
                if (event)
                {
                    last.erase(dir_text);
                }
                else
                {
                    const auto it = last.find(dir_text);
                    if (it != last.end() && it->second == key)
                    {
                        return;
                    }
                    last[dir_text] = key;
                }
            }
            const std::string line = "gate-lock reclaim decision=" + label + " dir=" + dir_text + " checkerPid=" +
                std::to_string(current_process_pid()) + " resolvedPid=" + (resolved_pid ? std::to_string(*resolved_pid) : std::string("unknown")) +
                " ageSec=" + (age_sec ? std::to_string(*age_sec) : std::string("unknown")) + " testImage=" + std::string(test_image) +
                " owner=\"" + owner.substr(0, 512) + "\"";
            kaarne::append_server_log_line(line);
        }

        // Seconds since `path` was last written, or nullopt if unreadable.
        [[nodiscard]] std::optional<long long> path_age_sec(const std::filesystem::path& path)
        {
            std::error_code ec;
            const auto written = std::filesystem::last_write_time(path, ec);
            if (ec)
            {
                return std::nullopt;
            }
            const auto age = std::filesystem::file_time_type::clock::now() - written;
            return static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(age).count());
        }

        // Seconds since owner.txt was last written, or nullopt if unreadable.
        [[nodiscard]] std::optional<long long> gate_lock_owner_age_sec(const std::filesystem::path& dir)
        {
            return path_age_sec(dir / std::string(kGateLockOwnerFileName));
        }

        // An unparseable-owner lock's age: the YOUNGER of
        // the dir's mtime (moves on every entry create/rename inside it) and
        // owner.txt's, when that exists. Any unreadable mtime = nullopt
        // (treated as recent: never reclaimed).
        [[nodiscard]] std::optional<long long> unparseable_gate_lock_age_sec(const std::filesystem::path& dir)
        {
            const auto dir_age = path_age_sec(dir);
            if (!dir_age)
            {
                return std::nullopt;
            }
            const std::filesystem::path owner_path = dir / std::string(kGateLockOwnerFileName);
            std::error_code ec;
            if (std::filesystem::exists(owner_path, ec) || ec)
            {
                const auto owner_age = path_age_sec(owner_path);
                if (!owner_age)
                {
                    return std::nullopt;
                }
                return std::min(*dir_age, *owner_age);
            }
            return dir_age;
        }

        [[nodiscard]] std::string utc_now_iso()
        {
            const std::time_t now = std::time(nullptr);
            std::tm utc{};
            Platform::utc_tm(now, utc);
            char stamp[32] = {};
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
            return stamp;
        }

        // One line per field; values never contain a newline (messages are
        // built here from rendered owners).
        bool write_gate_lock_reclaim_record(const std::filesystem::path& gate_lock_dir, const GateLockReclaimRecord& record)
        {
            const std::filesystem::path final_path = gate_lock_reclaim_record_path(gate_lock_dir);
            std::filesystem::path tmp_path = final_path;
            tmp_path += ".tmp-" + std::to_string(current_process_pid());
            {
                std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
                if (!out.is_open())
                {
                    return false;
                }
                out << "at=" << record.at << "\nmessage=" << record.message << "\nreported=" << record.reported_to << "\n";
                if (!out)
                {
                    return false;
                }
            }
            std::error_code ec;
            std::filesystem::rename(tmp_path, final_path, ec);
            if (ec)
            {
                std::error_code remove_ec;
                std::filesystem::remove(tmp_path, remove_ec);
                return false;
            }
            return true;
        }
    } // namespace

    bool gate_lock_owner_parses(std::string_view owner)
    {
        return parse_gate_lock_owner_pid(owner).has_value() || parse_gate_lock_owner_winpid(owner).has_value();
    }

    std::string gate_lock_owner_display(std::string_view owner)
    {
        if (gate_lock_owner_parses(owner))
        {
            return std::string(owner);
        }
        return "<unparseable, " + std::to_string(owner.size()) + " bytes>";
    }

    std::filesystem::path gate_lock_reclaim_record_path(const std::filesystem::path& gate_lock_dir)
    {
        std::filesystem::path path = gate_lock_dir;
        path += ".last-reclaim";
        return path;
    }

    std::optional<GateLockReclaimRecord> read_gate_lock_reclaim_record(const std::filesystem::path& gate_lock_dir)
    {
        const auto content = read_gate_file_shared(gate_lock_reclaim_record_path(gate_lock_dir));
        if (!content)
        {
            return std::nullopt;
        }
        GateLockReclaimRecord record;
        std::istringstream lines(*content);
        std::string line;
        while (std::getline(lines, line))
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            if (line.starts_with("at="))
            {
                record.at = line.substr(3);
            }
            else if (line.starts_with("message="))
            {
                record.message = line.substr(8);
            }
            else if (line.starts_with("reported="))
            {
                record.reported_to = line.substr(9);
            }
        }
        if (record.message.empty())
        {
            return std::nullopt;
        }
        return record;
    }

    std::optional<std::string> claim_unreported_gate_lock_reclaim(const std::filesystem::path& gate_lock_dir, const std::string& job_id)
    {
        auto record = read_gate_lock_reclaim_record(gate_lock_dir);
        if (!record || !record->reported_to.empty())
        {
            return std::nullopt;
        }
        record->reported_to = job_id.empty() ? std::string("-") : job_id;
        (void)write_gate_lock_reclaim_record(gate_lock_dir, *record);
        return record->message + " (at " + record->at + ")";
    }

    GateLockStaleCheck reclaim_stale_gate_lock(const std::filesystem::path& dir, std::string_view test_image, GateLockReclaimInfo* info)
    {
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec) || ec)
        {
            return GateLockStaleCheck::Absent;
        }
        const std::filesystem::path owner_path = dir / std::string(kGateLockOwnerFileName);
        const auto owner = read_gate_lock_owner(dir);
        std::error_code owner_exists_ec;
        const bool owner_file_exists = std::filesystem::exists(owner_path, owner_exists_ec) || owner_exists_ec;
        const auto raw_pid = owner ? parse_gate_lock_owner_pid(*owner) : std::nullopt;
        const auto resolved_pid = owner ? resolve_gate_lock_owner_os_pid(*owner) : std::nullopt;
        // missing owner.txt, or one with no pid token at all
        // (empty, NUL-filled by a power loss, garbage). An owner.txt that
        // exists but cannot be read is NOT this: it is never judged.
        const bool unparseable = owner ? !gate_lock_owner_parses(*owner) : !owner_file_exists;
        const auto age_sec = unparseable ? unparseable_gate_lock_age_sec(dir) : gate_lock_owner_age_sec(dir);
        const std::string owner_label =
            owner ? gate_lock_owner_display(*owner) : std::string(owner_file_exists ? "(owner.txt unreadable)" : "(no owner.txt)");
        const auto decide = [&](GateLockStaleCheck decision) {
            log_gate_lock_decision(dir, decision, owner_label, resolved_pid, age_sec, test_image);
            return decision;
        };
        if (!owner && !unparseable)
        {
            return decide(GateLockStaleCheck::NoOwnerRecord); // unreadable owner.txt: never judged
        }
        if (unparseable)
        {
            // A legitimate holder writes owner.txt (with pid=) within
            // milliseconds of its mkdir, so inside the grace this is still
            // "a runner between its mkdir and its echo": kept.
            if (!age_sec || *age_sec < kUnparseableGateLockOwnerGrace.count())
            {
                return decide(GateLockStaleCheck::NoOwnerRecord);
            }
        }
        const ProcessSnapshot snapshot = take_process_snapshot();
        if (!snapshot.ok)
        {
            return decide(GateLockStaleCheck::OwnerAlive); // unknown -> treat as live, never remove
        }
        if (resolved_pid)
        {
            // Half 1 of the dual check: the resolved owner pid must be
            // CONFIRMED dead.
            if (pid_is_live(snapshot, *resolved_pid))
            {
                return decide(GateLockStaleCheck::OwnerAlive);
            }
        }
        else if (raw_pid && pid_is_live(snapshot, *raw_pid))
        {
            // UNKNOWN pid that happens to name a live process: proves
            // nothing either way -- keep (the conservative direction).
            return decide(GateLockStaleCheck::OwnerAlive);
        }
        // Half 2 of the dual check, for EVERY kind (an unparseable owner
        // has no pid half): no test image running.
        if (image_is_running(snapshot, test_image))
        {
            return decide(GateLockStaleCheck::TestImageRunning);
        }
        // An UNKNOWN pid is never "dead": it additionally needs age.
        if (!unparseable && !resolved_pid &&
            (!age_sec || *age_sec < std::chrono::duration_cast<std::chrono::seconds>(kUnresolvedGateLockStaleAge).count()))
        {
            return decide(GateLockStaleCheck::UnresolvedOwnerRecent);
        }

        // Stale by BOTH halves of the rule. Rename it aside first, then
        // re-verify the owner text in the renamed copy -- if it no longer
        // matches what was just judged stale, somebody reclaimed and
        // re-took the lock in between: put it back rather than delete it.
        // An unparseable owner (possibly "no owner.txt" on both sides) also
        // re-checks the copy's AGE: a dir freshly re-created by another
        // runner that has not written owner.txt yet is young, and goes back.
        const std::filesystem::path tombstone = dir.parent_path() /
            (kaarne::utf8_string(dir.filename()) + ".stale-" + std::to_string(current_process_pid()) + "-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::rename(dir, tombstone, ec);
        if (ec)
        {
            return decide(GateLockStaleCheck::RemoveFailed);
        }
        const auto moved_owner = read_gate_lock_owner(tombstone);
        bool same_lock = moved_owner == owner;
        if (same_lock && unparseable)
        {
            const auto moved_age = unparseable_gate_lock_age_sec(tombstone);
            same_lock = moved_age && *moved_age >= kUnparseableGateLockOwnerGrace.count();
        }
        if (!same_lock)
        {
            std::error_code back_ec;
            std::filesystem::rename(tombstone, dir, back_ec);
            return decide(GateLockStaleCheck::RemoveFailed);
        }
        std::uintmax_t owner_bytes = 0;
        if (unparseable && owner)
        {
            std::error_code size_ec;
            owner_bytes = std::filesystem::file_size(tombstone / std::string(kGateLockOwnerFileName), size_ec);
            if (size_ec)
            {
                owner_bytes = owner->size();
            }
        }
        std::filesystem::remove_all(tombstone, ec);

        // The human line: server.log, the reclaim record
        // (`build status` gateLock.lastReclaim), and the next job's own log.
        GateLockReclaimInfo reclaimed;
        reclaimed.unparseable_owner = unparseable;
        reclaimed.owner_missing = unparseable && !owner;
        reclaimed.owner_bytes = owner_bytes;
        reclaimed.age_sec = age_sec.value_or(0);
        if (unparseable)
        {
            reclaimed.message = "gate lock reclaimed: unparseable owner (" +
                (owner ? std::to_string(owner_bytes) + " bytes" : std::string("missing owner.txt")) + ", age " + std::to_string(reclaimed.age_sec) +
                "s)";
        }
        else
        {
            reclaimed.message = "gate lock reclaimed: owner pid " + std::to_string(resolved_pid.value_or(raw_pid.value_or(0))) +
                (resolved_pid ? " dead" : " unresolved and older than " + std::to_string(kUnresolvedGateLockStaleAge.count()) + " min") + ", no " +
                std::string(test_image) + " running";
        }
        kaarne::append_server_log_line(reclaimed.message + " dir=" + kaarne::utf8_string(dir) + " checkerPid=" + std::to_string(current_process_pid()));
        (void)write_gate_lock_reclaim_record(dir, GateLockReclaimRecord{utc_now_iso(), reclaimed.message, std::string()});
        if (info != nullptr)
        {
            *info = std::move(reclaimed);
        }
        return decide(GateLockStaleCheck::Reclaimed);
    }

    std::string gate_lock_owner_stale_note(std::string_view owner)
    {
        const auto pid = resolve_gate_lock_owner_os_pid(owner);
        if (pid && !os_process_is_alive(*pid))
        {
            return " -- stale (owner pid dead)";
        }
        return {};
    }

    ManualGateRelease release_manual_gate_lock(const std::filesystem::path& dir, std::string_view who, std::string* owner_out)
    {
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec) || ec)
        {
            return ManualGateRelease::Absent;
        }
        const auto owner = read_gate_lock_owner(dir);
        if (owner_out != nullptr)
        {
            *owner_out = owner.value_or("");
        }
        const auto decide = [&](ManualGateRelease result, std::string_view label) {
            kaarne::append_server_log_line("gate-lock manual-release decision=" + std::string(label) + " dir=" + kaarne::utf8_string(dir) +
                " checkerPid=" + std::to_string(current_process_pid()) + " who=\"" + std::string(who.substr(0, 256)) + "\" owner=\"" +
                owner.value_or("(no owner.txt)").substr(0, 512) + "\"");
            return result;
        };
        if (!owner || owner->empty())
        {
            return decide(ManualGateRelease::NoOwnerRecord, "no-owner-record");
        }
        if (is_daemon_gate_lock_owner(*owner))
        {
            return decide(ManualGateRelease::DaemonOwner, "daemon-owner");
        }
        const bool matches = !who.empty() && owner->starts_with(who) &&
            (owner->size() == who.size() || std::isspace(static_cast<unsigned char>((*owner)[who.size()])) != 0);
        if (!matches)
        {
            return decide(ManualGateRelease::NotOwner, "not-owner");
        }
        const std::filesystem::path tombstone = dir.parent_path() /
            (kaarne::utf8_string(dir.filename()) + ".release-" + std::to_string(current_process_pid()) + "-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::rename(dir, tombstone, ec);
        if (ec)
        {
            return decide(ManualGateRelease::RemoveFailed, "remove-failed");
        }
        const auto moved_owner = read_gate_lock_owner(tombstone);
        if (!moved_owner || *moved_owner != *owner)
        {
            std::error_code back_ec;
            std::filesystem::rename(tombstone, dir, back_ec);
            return decide(ManualGateRelease::RemoveFailed, "remove-failed");
        }
        std::filesystem::remove_all(tombstone, ec);
        return decide(ManualGateRelease::Released, "released");
    }

    // ======================================================================
    // See
    // the header's own comments on os_process_is_alive and
    // release_gate_lock_if_owned_by_dead_job.
    // ======================================================================

    bool os_process_is_alive(long long pid)
    {
        if (pid <= 0)
        {
            return false;
        }
        // Platform::process_liveness is this exact rule
        // (OpenProcess(SYNCHRONIZE | QUERY_LIMITED): "no such pid" is dead, any
        // other refusal is alive, a signalled handle is dead). POSIX: a zombie
        // counts as exited (kill(pid, 0) would call it alive).
        const auto liveness = Platform::process_liveness(pid);
        return liveness == Platform::Liveness::alive || liveness == Platform::Liveness::unknown;
    }

    std::string gate_lock_job_release_label(GateLockJobRelease result)
    {
        switch (result)
        {
        case GateLockJobRelease::NotOwned:
            return "not-owned";
        case GateLockJobRelease::OwnerAlive:
            return "owner-alive";
        case GateLockJobRelease::Released:
            return "released";
        case GateLockJobRelease::RemoveFailed:
            return "remove-failed";
        }
        return "unknown";
    }

    namespace
    {
        void log_gate_lock_job_release(
            const std::filesystem::path& dir, const std::string& job_id, GateLockJobRelease result, const std::string& owner,
            std::optional<long long> resolved_pid)
        {
            const std::string line = "gate-lock job-release decision=" + gate_lock_job_release_label(result) + " job=" + job_id +
                " dir=" + kaarne::utf8_string(dir) + " checkerPid=" + std::to_string(current_process_pid()) + " resolvedPid=" +
                (resolved_pid ? std::to_string(*resolved_pid) : std::string("unknown")) + " owner=\"" + owner.substr(0, 512) + "\"";
            kaarne::append_server_log_line(line);
        }
    } // namespace

    GateLockJobRelease release_gate_lock_if_owned_by_dead_job(const std::filesystem::path& dir, const std::string& job_id)
    {
        if (job_id.empty())
        {
            return GateLockJobRelease::NotOwned;
        }
        const auto owner = read_gate_lock_owner(dir);
        if (!owner || owner->find(daemon_gate_lock_owner_marker(job_id)) == std::string::npos)
        {
            return GateLockJobRelease::NotOwned;
        }
        const auto resolved_pid = resolve_gate_lock_owner_os_pid(*owner);
        const auto decide = [&](GateLockJobRelease result) {
            log_gate_lock_job_release(dir, job_id, result, *owner, resolved_pid);
            return result;
        };
        if (!resolved_pid || os_process_is_alive(*resolved_pid))
        {
            // A daemon owner line always carries pid=/winpid=; one that does
            // not proves nothing -- keep it (the lazy reclaim still applies).
            return decide(GateLockJobRelease::OwnerAlive);
        }

        // Same rename-aside + re-verify as reclaim_stale_gate_lock: if the
        // owner text changed between the read above and the rename (the
        // host rewrote its pid, or someone re-took the lock), put it back.
        std::error_code ec;
        const std::filesystem::path tombstone = dir.parent_path() /
            (kaarne::utf8_string(dir.filename()) + ".job-release-" + std::to_string(current_process_pid()) + "-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::rename(dir, tombstone, ec);
        if (ec)
        {
            return decide(GateLockJobRelease::RemoveFailed);
        }
        const auto moved_owner = read_gate_lock_owner(tombstone);
        if (!moved_owner || *moved_owner != *owner)
        {
            std::error_code back_ec;
            std::filesystem::rename(tombstone, dir, back_ec);
            return decide(GateLockJobRelease::RemoveFailed);
        }
        std::filesystem::remove_all(tombstone, ec);
        return decide(GateLockJobRelease::Released);
    }

    // ======================================================================
    // The ticket ledger.
    // See the header's own section comment for the shape and the rules.
    // ======================================================================

    std::filesystem::path gate_ticket_dir(const std::filesystem::path& gate_lock_dir)
    {
        std::filesystem::path dir = gate_lock_dir;
        dir += ".queue";
        return dir;
    }

    std::string gate_ticket_key_from_utc(std::string_view iso_utc)
    {
        std::string digits;
        for (char c : iso_utc)
        {
            if (c >= '0' && c <= '9')
            {
                digits.push_back(c);
            }
        }
        if (digits.size() < 14)
        {
            return {};
        }
        digits.resize(17, '0');
        return digits;
    }

    std::string utc_now_iso_millis()
    {
        const auto now = std::chrono::system_clock::now();
        const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
        std::tm utc{};
        Platform::utc_tm(seconds, utc);
        char stamp[32] = {};
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%S", &utc);
        char out[48] = {};
        std::snprintf(out, sizeof(out), "%s.%03dZ", stamp, static_cast<int>(millis));
        return out;
    }

    std::string gate_ticket_key_now()
    {
        return gate_ticket_key_from_utc(utc_now_iso_millis());
    }

    // The three below on Platform::ProcessTable (Windows:
    // the same GetProcessTimes / Toolhelp walk / OpenProcess calls; POSIX: a
    // real start token, not 0, so the ticket ledger's pid-reuse
    // check works there too).
    unsigned long long current_process_start_time()
    {
        return Platform::current_start_token();
    }

    std::optional<long long> current_parent_process_pid()
    {
        return Platform::current_parent_pid();
    }

    GateTicketHolder gate_ticket_holder_state(long long pid, unsigned long long start_time)
    {
        if (pid <= 0)
        {
            return GateTicketHolder::Unknown;
        }
        switch (Platform::process_liveness(pid))
        {
        case Platform::Liveness::gone:
            return GateTicketHolder::Dead; // no such process
        case Platform::Liveness::exited:
            return GateTicketHolder::Dead; // exited; only a lingering handle (or an unreaped zombie) keeps the object
        case Platform::Liveness::unknown:
            return GateTicketHolder::Unknown; // access denied proves nothing -- kept
        case Platform::Liveness::alive:
            break;
        }
        if (start_time != 0)
        {
            if (const auto created = Platform::start_token_of_any(pid); created && *created != start_time)
            {
                return GateTicketHolder::Dead; // pid reused by another process
            }
        }
        return GateTicketHolder::Alive;
    }

    std::string format_daemon_gate_ticket_owner(
        const std::string& job_id, const std::string& session_id, const std::string& action, const std::string& queued_at, std::string_view phase)
    {
        return "daemon job " + job_id + " session " + (session_id.empty() ? std::string("-") : session_id) + " action=" +
            (action.empty() ? std::string("-") : action) + " queuedAt=" + (queued_at.empty() ? std::string("-") : queued_at) +
            (phase.empty() ? std::string() : " phase=" + std::string(phase));
    }

    namespace
    {
        [[nodiscard]] std::optional<std::string> owner_field_token(std::string_view owner, std::string_view key)
        {
            std::optional<std::string> found;
            std::size_t from = 0;
            while (from <= owner.size())
            {
                const auto pos = owner.find(key, from);
                if (pos == std::string_view::npos)
                {
                    break;
                }
                from = pos + 1;
                if (pos != 0 && !std::isspace(static_cast<unsigned char>(owner[pos - 1])))
                {
                    continue;
                }
                const std::size_t begin = pos + key.size();
                std::size_t end = begin;
                while (end < owner.size() && !std::isspace(static_cast<unsigned char>(owner[end])))
                {
                    ++end;
                }
                found = std::string(owner.substr(begin, end - begin));
            }
            return found;
        }

        [[nodiscard]] unsigned long long parse_u64(std::string_view text)
        {
            unsigned long long value = 0;
            for (char c : text)
            {
                if (c < '0' || c > '9')
                {
                    return 0;
                }
                value = value * 10 + static_cast<unsigned long long>(c - '0');
            }
            return value;
        }

        [[nodiscard]] std::vector<std::string> split_words(std::string_view text)
        {
            std::vector<std::string> out;
            std::istringstream in{std::string(text)};
            std::string word;
            while (in >> word)
            {
                out.push_back(word);
            }
            return out;
        }

        void log_gate_ticket_drop(const GateTicket& ticket, std::string_view reason)
        {
            const std::string line = "gate-ticket drop reason=" + std::string(reason) + " ticket=" + kaarne::utf8_string(ticket.path) +
                " checkerPid=" + std::to_string(current_process_pid()) + " owner=\"" + ticket.owner.substr(0, 512) + "\"";
            kaarne::append_server_log_line(line);
        }

        [[nodiscard]] std::optional<long long> file_age_sec(const std::filesystem::path& path)
        {
            std::error_code ec;
            const auto written = std::filesystem::last_write_time(path, ec);
            if (ec)
            {
                return std::nullopt;
            }
            return static_cast<long long>(
                std::chrono::duration_cast<std::chrono::seconds>(std::filesystem::file_time_type::clock::now() - written).count());
        }

        std::atomic<unsigned long long>& gate_ticket_nonce_counter()
        {
            static std::atomic<unsigned long long> counter{0};
            return counter;
        }
    } // namespace

    GateTicket parse_gate_ticket(const std::filesystem::path& path, std::string_view content)
    {
        GateTicket ticket;
        ticket.path = path;
        const std::string name = kaarne::utf8_string(path.filename());
        ticket.key = name.substr(0, name.find('-'));
        ticket.owner = trim_copy(std::string(content));
        ticket.pid = resolve_gate_lock_owner_os_pid(ticket.owner);
        if (!ticket.pid)
        {
            ticket.pid = parse_gate_lock_owner_pid(ticket.owner);
        }
        if (auto start = owner_field_token(ticket.owner, "start="))
        {
            ticket.start_time = parse_u64(*start);
        }
        ticket.queued_at = owner_field_token(ticket.owner, "queuedAt=").value_or("");
        ticket.phase = owner_field_token(ticket.owner, "phase=").value_or("");
        if (ticket.owner.starts_with("daemon job "))
        {
            ticket.daemon = true;
            const auto words = split_words(ticket.owner);
            if (words.size() > 2)
            {
                ticket.job_id = words[2];
            }
            if (words.size() > 4 && words[3] == "session" && words[4] != "-")
            {
                ticket.session_id = words[4];
            }
            ticket.action = owner_field_token(ticket.owner, "action=").value_or("");
            if (ticket.action == "-")
            {
                ticket.action.clear();
            }
        }
        return ticket;
    }

    std::optional<std::filesystem::path> create_gate_ticket(const std::filesystem::path& ticket_dir, const std::string& key,
        const std::string& owner_text, std::optional<long long> pid, std::optional<unsigned long long> start_time)
    {
        if (key.empty())
        {
            return std::nullopt;
        }
        std::error_code ec;
        std::filesystem::create_directories(ticket_dir, ec);
        const long long holder_pid = pid.value_or(current_process_pid());
        const unsigned long long holder_start = start_time.value_or(current_process_start_time());
        const unsigned long long nonce = (static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) % 1000000000ULL) * 1000ULL +
            (gate_ticket_nonce_counter().fetch_add(1) % 1000ULL);
        const std::string stem = key + "-" + std::to_string(holder_pid) + "-" + std::to_string(nonce);
        const std::filesystem::path final_path = ticket_dir / (stem + std::string(kGateTicketSuffix));
        const std::filesystem::path tmp_path = ticket_dir / (stem + std::string(kGateTicketSuffix) + ".tmp");
        {
            std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
            if (!out.is_open())
            {
                return std::nullopt;
            }
            out << owner_text << " pid=" << holder_pid << " winpid=" << holder_pid << " start=" << holder_start << "\n";
            if (!out)
            {
                return std::nullopt;
            }
        }
        std::filesystem::rename(tmp_path, final_path, ec);
        if (ec)
        {
            std::error_code remove_ec;
            std::filesystem::remove(tmp_path, remove_ec);
            return std::nullopt;
        }
        return final_path;
    }

    std::vector<GateTicket> list_gate_tickets(const std::filesystem::path& ticket_dir, bool prune, const std::filesystem::path& keep)
    {
        std::vector<GateTicket> out;
        std::error_code ec;
        std::filesystem::directory_iterator it(ticket_dir, ec);
        if (ec)
        {
            return out;
        }
        const long long unresolved_age_sec = std::chrono::duration_cast<std::chrono::seconds>(kUnresolvedGateLockStaleAge).count();
        const long long heartbeat_stale_sec = std::chrono::duration_cast<std::chrono::seconds>(kGateTicketHeartbeatStaleAge).count();
        for (const auto& entry : it)
        {
            const std::filesystem::path path = entry.path();
            const std::string name = kaarne::utf8_string(path.filename());
            if (name.ends_with(std::string(kGateTicketSuffix) + ".tmp"))
            {
                // A writer that died between write and rename: never a
                // ticket; swept once it is clearly abandoned.
                if (prune)
                {
                    if (const auto age = file_age_sec(path); age && *age >= 600)
                    {
                        std::error_code remove_ec;
                        std::filesystem::remove(path, remove_ec);
                    }
                }
                continue;
            }
            if (!name.ends_with(kGateTicketSuffix))
            {
                continue;
            }
            const auto content = read_gate_file_shared(path);
            if (!content)
            {
                continue; // removed under us
            }
            GateTicket ticket = parse_gate_ticket(path, *content);
            if (prune && (keep.empty() || path != keep))
            {
                std::optional<std::string_view> drop_reason;
                const auto age = file_age_sec(path);
                if (ticket.pid)
                {
                    if (gate_ticket_holder_state(*ticket.pid, ticket.start_time) == GateTicketHolder::Dead)
                    {
                        drop_reason = "dead-holder";
                    }
                    else if (age && *age >= heartbeat_stale_sec)
                    {
                        // A live holder that stopped touching its ticket: a
                        // leaked or wedged waiter. Safe to drop -- a waiter
                        // that is merely slow re-creates it with the SAME
                        // key on its next tick (GateTicketHold::ensure).
                        drop_reason = "no-heartbeat";
                    }
                }
                else if (age && *age >= unresolved_age_sec)
                {
                    drop_reason = "unparseable-and-old";
                }
                if (drop_reason)
                {
                    std::error_code remove_ec;
                    std::filesystem::remove(path, remove_ec);
                    log_gate_ticket_drop(ticket, *drop_reason);
                    continue;
                }
            }
            out.push_back(std::move(ticket));
        }
        std::sort(out.begin(), out.end(), [](const GateTicket& a, const GateTicket& b) {
            if (a.key != b.key)
            {
                return a.key < b.key;
            }
            return a.path.filename().native() < b.path.filename().native();
        });
        return out;
    }

    int gate_ticket_position(const std::vector<GateTicket>& tickets, const std::filesystem::path& own)
    {
        for (std::size_t i = 0; i < tickets.size(); ++i)
        {
            if (tickets[i].path.filename() == own.filename())
            {
                return static_cast<int>(i) + 1;
            }
        }
        return 0;
    }

    int gate_tickets_ahead_of_key(const std::vector<GateTicket>& tickets, const std::string& key, const std::filesystem::path& own)
    {
        if (!own.empty())
        {
            if (const int position = gate_ticket_position(tickets, own); position > 0)
            {
                return position - 1;
            }
        }
        int ahead = 0;
        for (const auto& ticket : tickets)
        {
            if (ticket.key <= key)
            {
                ++ahead;
            }
        }
        return ahead;
    }

    GateTicketHold::GateTicketHold(std::filesystem::path ticket_dir, std::string key, std::string owner_text)
        : dir_(std::move(ticket_dir)), key_(std::move(key)), owner_text_(std::move(owner_text))
    {
        (void)ensure();
    }

    GateTicketHold::~GateTicketHold()
    {
        release();
    }

    bool GateTicketHold::ensure()
    {
        std::error_code ec;
        if (active_ && std::filesystem::exists(path_, ec) && !ec)
        {
            // The heartbeat: a live waiter's ticket stays younger than
            // kGateTicketHeartbeatStaleAge (every waiter calls this each tick).
            std::error_code touch_ec;
            std::filesystem::last_write_time(path_, std::filesystem::file_time_type::clock::now(), touch_ec);
            return true;
        }
        if (auto created = create_gate_ticket(dir_, key_, owner_text_))
        {
            path_ = *created;
            active_ = true;
            return true;
        }
        active_ = false;
        return false;
    }

    void GateTicketHold::release()
    {
        if (active_)
        {
            active_ = false;
            // Readers share DELETE (read_gate_file_shared), so this succeeds
            // at once; the bounded retry only covers a foreign reader (an AV
            // scanner, an older kaarne.exe) holding it for a moment. A ticket
            // that still survives ages out via the heartbeat rule.
            for (int attempt = 0; attempt < 50; ++attempt)
            {
                std::error_code ec;
                std::filesystem::remove(path_, ec);
                if (!ec)
                {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            std::cerr << "Kaarne: gate ticket " << kaarne::utf8_string(path_) << " could not be removed (left to the heartbeat rule)" << std::endl;
        }
    }

    std::chrono::milliseconds gate_head_poll_interval()
    {
        return std::min(std::chrono::milliseconds(500), BuildJobRegistry::instance().gate_lock_poll_interval());
    }

    std::chrono::milliseconds gate_waiter_poll_interval()
    {
        return std::min(std::chrono::milliseconds(1000), BuildJobRegistry::instance().gate_lock_poll_interval());
    }

    GateTakeResult take_gate_lock_fifo(const GateTakeOptions& options)
    {
        const auto deadline = std::chrono::steady_clock::now() + options.timeout;
        const std::string key = options.key.empty() ? gate_ticket_key_now() : options.key;
        GateTicketHold hold(gate_ticket_dir(options.gate_dir), key, options.ticket_owner_text);
        if (!hold.active())
        {
            return GateTakeResult::Unavailable;
        }
        int last_position = -1;
        for (;;)
        {
            if (options.cancelled && options.cancelled())
            {
                return GateTakeResult::Cancelled;
            }
            (void)hold.ensure();
            const auto tickets = list_gate_tickets(hold.dir(), /*prune=*/true, hold.path());
            const int position = gate_ticket_position(tickets, hold.path());
            if (position != last_position)
            {
                last_position = position;
                if (options.on_position)
                {
                    options.on_position(position, static_cast<int>(tickets.size()), tickets.empty() ? std::string() : tickets.front().owner);
                }
            }
            if (position == 1)
            {
                for (int attempt = 0; attempt < 2; ++attempt)
                {
                    if (try_create_gate_lock(options.gate_dir, options.lock_owner_text))
                    {
                        // Lock first, THEN drop the ticket: the next waiter can
                        // become head only once the lock is already ours.
                        hold.release();
                        return GateTakeResult::Acquired;
                    }
                    if (reclaim_stale_gate_lock(options.gate_dir, options.test_image) != GateLockStaleCheck::Reclaimed)
                    {
                        break;
                    }
                }
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                return GateTakeResult::TimedOut;
            }
            auto interval = position == 1 ? gate_head_poll_interval() : gate_waiter_poll_interval();
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            std::this_thread::sleep_for(std::min(interval, std::max(remaining, std::chrono::milliseconds(1))));
        }
    }

    // ======================================================================
    // concurrent-phase
    // slots. See the header's own section comment for the rules.
    // ======================================================================

    std::filesystem::path gate_slot_dir(const std::filesystem::path& gate_lock_dir)
    {
        std::filesystem::path dir = gate_lock_dir;
        dir += ".slots";
        return dir;
    }

    std::filesystem::path web_slot_dir(const std::filesystem::path& gate_lock_dir)
    {
        std::filesystem::path dir = gate_lock_dir;
        dir += ".web-slots";
        return dir;
    }

    std::string format_daemon_gate_slot_owner(
        const std::string& job_id, const std::string& session_id, const std::string& action, std::string_view phase)
    {
        return "daemon job " + job_id + " session " + (session_id.empty() ? std::string("-") : session_id) + " action=" +
            (action.empty() ? std::string("-") : action) + " phase=" + std::string(phase);
    }

    namespace
    {
        // One exclusive create: true iff THIS call created `path` (and wrote
        // `content` into it). An existing file (another holder) is false.
        [[nodiscard]] bool create_file_exclusive(const std::filesystem::path& path, const std::string& content)
        {
#ifdef _WIN32
            HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                return false;
            }
            DWORD written = 0;
            const BOOL ok = WriteFile(handle, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
            CloseHandle(handle);
            if (!ok || written != content.size())
            {
                std::error_code ec;
                std::filesystem::remove(path, ec);
                return false;
            }
            return true;
#else
            std::FILE* file = std::fopen(path.c_str(), "wx");
            if (file == nullptr)
            {
                return false;
            }
            const bool ok = std::fwrite(content.data(), 1, content.size(), file) == content.size();
            std::fclose(file);
            if (!ok)
            {
                std::error_code ec;
                std::filesystem::remove(path, ec);
            }
            return ok;
#endif
        }
    } // namespace

    std::vector<GateTicket> list_gate_slots(const std::filesystem::path& slot_dir, bool prune)
    {
        std::vector<GateTicket> out;
        std::error_code ec;
        std::filesystem::directory_iterator it(slot_dir, ec);
        if (ec)
        {
            return out;
        }
        const long long unresolved_age_sec = std::chrono::duration_cast<std::chrono::seconds>(kUnresolvedGateLockStaleAge).count();
        for (const auto& entry : it)
        {
            const std::filesystem::path path = entry.path();
            if (!kaarne::utf8_string(path.filename()).ends_with(kGateSlotSuffix))
            {
                continue;
            }
            const auto content = read_gate_file_shared(path);
            if (!content)
            {
                continue; // released under us
            }
            GateTicket slot = parse_gate_ticket(path, *content);
            if (prune)
            {
                std::optional<std::string_view> drop_reason;
                if (slot.pid)
                {
                    if (gate_ticket_holder_state(*slot.pid, slot.start_time) == GateTicketHolder::Dead)
                    {
                        drop_reason = "dead-holder";
                    }
                }
                else if (const auto age = file_age_sec(path); age && *age >= unresolved_age_sec)
                {
                    drop_reason = "unparseable-and-old";
                }
                if (drop_reason)
                {
                    std::error_code remove_ec;
                    std::filesystem::remove(path, remove_ec);
                    log_gate_ticket_drop(slot, std::string("slot-") + std::string(*drop_reason));
                    continue;
                }
            }
            out.push_back(std::move(slot));
        }
        std::sort(out.begin(), out.end(),
            [](const GateTicket& a, const GateTicket& b) { return a.path.filename().native() < b.path.filename().native(); });
        return out;
    }

    GateSlotHold::~GateSlotHold()
    {
        release();
    }

    bool GateSlotHold::try_acquire(
        const std::filesystem::path& slot_dir, int capacity, const std::string& owner_text, std::string_view prefix)
    {
        if (held())
        {
            return true;
        }
        std::error_code ec;
        std::filesystem::create_directories(slot_dir, ec);
        (void)list_gate_slots(slot_dir, /*prune=*/true);
        const long long pid = current_process_pid();
        const std::string content = owner_text + " pid=" + std::to_string(pid) + " winpid=" + std::to_string(pid) +
            " start=" + std::to_string(current_process_start_time()) + "\n";
        for (int i = 0; i < std::max(1, capacity); ++i)
        {
            const std::filesystem::path candidate = slot_dir / (std::string(prefix) + std::to_string(i) + std::string(kGateSlotSuffix));
            if (create_file_exclusive(candidate, content))
            {
                path_ = candidate;
                return true;
            }
        }
        return false;
    }

    void GateSlotHold::release()
    {
        if (path_.empty())
        {
            return;
        }
        const std::filesystem::path path = std::exchange(path_, {});
        for (int attempt = 0; attempt < 50; ++attempt)
        {
            std::error_code ec;
            std::filesystem::remove(path, ec);
            if (!ec)
            {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::cerr << "Kaarne: gate slot " << kaarne::utf8_string(path) << " could not be removed (left to the dead-holder rule)" << std::endl;
    }

    std::string gate_reader_block_reason(const std::filesystem::path& gate_lock_dir)
    {
        return gate_reader_block_reason(gate_lock_dir, {}, {});
    }

    std::string gate_priority_ticket_key(std::string_view key)
    {
        if (key.empty())
        {
            return {};
        }
        return std::string(kGatePriorityKeyPrefix) + std::string(key);
    }

    std::string gate_reader_block_reason(const std::filesystem::path& gate_lock_dir, std::string_view own_key, const std::filesystem::path& own_ticket)
    {
        std::error_code ec;
        if (std::filesystem::exists(gate_lock_dir, ec) && !ec)
        {
            const auto owner = read_gate_lock_owner(gate_lock_dir);
            // A dead owner pid is named, so a reader of the
            // queueReason sees a stale lock rather than contention.
            return "the machine-wide gate lock is held" +
                (owner ? " by " + owner->substr(0, 512) + gate_lock_owner_stale_note(*owner) : std::string(" (owner.txt not written yet)"));
        }
        // Pruned like every other lister (a dead or un-heartbeated
        // ticket never blocks) -- a reader must never wait on a leaked ticket.
        auto tickets = list_gate_tickets(gate_ticket_dir(gate_lock_dir), /*prune=*/true, own_ticket);
        if (!own_key.empty())
        {
            // FIFO reader: only the tickets queued AHEAD of this
            // reader's own key count (a key tie: by file name, as the
            // ledger orders it; without an own ticket a tie blocks).
            const std::filesystem::path own_name = own_ticket.filename();
            std::erase_if(tickets, [&](const GateTicket& ticket) {
                if (!own_name.empty() && ticket.path.filename() == own_name)
                {
                    return true;
                }
                if (ticket.key != own_key)
                {
                    return !(ticket.key < own_key);
                }
                return !own_name.empty() && !(ticket.path.filename().native() < own_name.native());
            });
            if (!tickets.empty())
            {
                return std::to_string(tickets.size()) + " ticket(s) queued for the gate lock AHEAD of this job (head: " +
                    tickets.front().owner.substr(0, 512) + ") -- a FIFO reader (a scoped job's quick step, a full gate's concurrent phase) yields to older waiters, never to younger ones";
            }
            return {};
        }
        if (!tickets.empty())
        {
            return std::to_string(tickets.size()) + " ticket(s) queued for the gate lock (head: " + tickets.front().owner.substr(0, 512) +
                ") -- concurrent phases yield to a waiting exclusive phase";
        }
        return {};
    }
} // namespace kaarne::Orchestrator
