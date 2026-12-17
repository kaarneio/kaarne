// SPDX-License-Identifier: AGPL-3.0-or-later
// See AgentHostClient.hpp.
// attach (adopt), explicit acks, record-boundary reads,
// the client lookup and the dead-host spool reader.
// The in-process re-attach after a HostAlive loss (the
// adopt handshake shared by attach() and the reader thread) and abandon_input() waking a writer blocked in the pipe.

#include "kaarne/Orchestrator/AgentHostClient.hpp"
#include "kaarne/Brand.hpp"
#include "kaarne/Orchestrator/SessionHarness.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp" // agent_desktop_for_spawn (the host's desktop)

#include "kaarne/AgentHost/HostEndpoint.hpp"
#include "kaarne/AgentHost/HostServer.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Platform/DetachedLaunch.hpp"
#include "kaarne/Platform/LocalPipe.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Platform/ProcessTable.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <stop_token>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

namespace kaarne::Orchestrator
{
    namespace
    {
        using AgentHost::FrameKind;

        constexpr auto kDefaultReadyTimeout = std::chrono::milliseconds(10000);
        constexpr auto kConnectTimeout = std::chrono::milliseconds(5000);
        constexpr auto kHelloTimeout = std::chrono::milliseconds(10000);
        constexpr auto kSpecWriteTimeout = std::chrono::milliseconds(5000);
        constexpr auto kDefaultRowRetryWindow = std::chrono::milliseconds(30000);
        constexpr auto kRowRetryInterval = std::chrono::milliseconds(100);
        constexpr auto kFrameWriteTimeout = std::chrono::milliseconds(10000);
        constexpr auto kControlReplyTimeout = std::chrono::milliseconds(10000);
        // How long interrupt() waits for the harness's own control_response before the console fallback -- the
        // in-process bound (ProcessSupervisor.cpp kControlResponseWaitMs), same value, same reasons.
        // The INPUT that carries the control_request is bounded by it too (a pipe write of one small line; a
        // host that cannot take it in that long has not delivered it, so the fallback policy decides).
        constexpr int kControlResponseWaitMs = 3000;
        // kill() waits this long for EXITED after KILL (the host tree-kills, then reports). Short on purpose: an
        // in-process kill() also returns before the exit is observed, and callers bound their own wait() after it.
        constexpr auto kKillWait = std::chrono::milliseconds(2000);
        constexpr auto kCloseInputWait = std::chrono::milliseconds(3000);
        constexpr auto kReadPoll = std::chrono::milliseconds(50);
        constexpr auto kDetachWriteTimeout = std::chrono::milliseconds(1000);
        constexpr auto kProcsPollInterval = std::chrono::milliseconds(1000);
        // How long the reader waits, after the pipe breaks with no EXITED, for the host's (pid, start
        // token) to be gone before calling it alive. A killed host's pipe breaks during its rundown, a moment before
        // the process reads as gone; a host that dropped us while alive stays alive.
        constexpr auto kHostLossSettle = std::chrono::milliseconds(3000);
        constexpr auto kHostLossPoll = std::chrono::milliseconds(50);
        // Adopt: 3 connect tries, 500 ms apart; the first replay frame within this bound.
        constexpr int kAttachConnectTries = 3;
        constexpr auto kAttachConnectSpacing = std::chrono::milliseconds(500);
        constexpr auto kAttachReplyTimeout = std::chrono::milliseconds(10000);
        constexpr auto kAttachFirstReplayTimeout = std::chrono::milliseconds(5000);
        // Re-attach (see the header): tries, first backoff (doubles per try, capped), and the per-try bounds --
        // shorter than the startup adopt's, and stop-aware, because the destructor joins the thread that runs them.
        constexpr int kReattachTries = 5;
        constexpr auto kReattachBackoff = std::chrono::milliseconds(200);
        constexpr auto kReattachBackoffCap = std::chrono::milliseconds(3200);
        constexpr auto kReattachConnectTimeout = std::chrono::milliseconds(500);
        constexpr auto kReattachReplyTimeout = std::chrono::milliseconds(2000);
        constexpr auto kReattachFirstReplayTimeout = std::chrono::milliseconds(2000);
        // abandon_input(): how long it keeps re-cancelling the stream until a writer blocked in the pipe left.
        constexpr auto kAbandonCancelBound = std::chrono::milliseconds(1000);
        constexpr auto kAbandonCancelSlice = std::chrono::milliseconds(25);
        // Every harness is newline-framed today (HarnessRecipe::spool_delimiter's default); the adopt path has no
        // recipe at hand, the launch path passes the recipe's.
        constexpr std::string_view kDefaultDelimiter = "\n";

        // Session id -> the live client this process launched/adopted (find_agent_host_client).
        std::mutex g_clients_mutex;
        std::unordered_map<std::string, std::weak_ptr<AgentHostClient>> g_clients;

        void register_client(const std::string& session_id, const std::shared_ptr<AgentHostClient>& client)
        {
            std::lock_guard<std::mutex> lock(g_clients_mutex);
            g_clients[session_id] = client;
        }

        // From ~AgentHostClient: drops the entry only when it no longer names a live client (a restart may already
        // have registered the session's next client).
        void unregister_client(const std::string& session_id)
        {
            std::lock_guard<std::mutex> lock(g_clients_mutex);
            if (auto it = g_clients.find(session_id); it != g_clients.end() && it->second.expired())
            {
                g_clients.erase(it);
            }
        }

        // How many of the first `take` bytes of `buffer` read_output() may hand out while the stream is open: up to
        // the end of the last delimiter within them; when there is none, the first whole record even if it is longer
        // than `take` (a budget is soft, a record is not split); 0 while no record is complete.
        [[nodiscard]] std::size_t record_boundary(const std::string& buffer, std::size_t take, std::string_view delimiter)
        {
            if (delimiter.empty() || take == 0)
            {
                return take;
            }
            if (take >= delimiter.size())
            {
                if (const std::size_t pos = buffer.rfind(delimiter, take - delimiter.size()); pos != std::string::npos)
                {
                    return pos + delimiter.size();
                }
            }
            if (const std::size_t pos = buffer.find(delimiter); pos != std::string::npos)
            {
                return pos + delimiter.size();
            }
            return 0;
        }

        thread_local const AgentHostLaunchScope* t_scope = nullptr;

        std::mutex g_overrides_mutex;
        AgentHostTestOverrides g_overrides;

        [[nodiscard]] AgentHostTestOverrides current_overrides()
        {
            std::lock_guard<std::mutex> lock(g_overrides_mutex);
            return g_overrides;
        }

        void log_line(const std::string& line) { kaarne::append_server_log_line(line); }

        [[nodiscard]] std::string exe_suffix() { return std::string_view(Platform::platform_name()) == "windows" ? ".exe" : ""; }

        // POSIX only (unused on Windows): the short directory a host socket falls back to when
        // <KAARNE_HOME>/agent-spool/<sid>-<nonce>.sock would overflow sun_path. $XDG_RUNTIME_DIR is already
        // per-user and short; else the temp dir with the user name in the directory name (0700, created by the
        // caller; another user's directory just fails the bind loudly).
        [[nodiscard]] std::filesystem::path short_runtime_dir()
        {
            if (auto runtime = getenv_string("XDG_RUNTIME_DIR"); runtime && !runtime->empty())
            {
                return std::filesystem::path(*runtime) / std::string(Brand::kAgentHostBinaryName);
            }
            std::string user = getenv_string("USER").value_or(getenv_string("LOGNAME").value_or(std::string()));
            if (user.empty())
            {
                user = "u";
            }
            std::error_code ec;
            std::filesystem::path base = std::filesystem::temp_directory_path(ec);
            if (ec || base.empty())
            {
                base = "/tmp";
            }
            return base / (std::string(Brand::kProductName) + "-ah-" + user);
        }

        [[nodiscard]] std::filesystem::path sibling(const std::string& name)
        {
            const std::filesystem::path self = Platform::self_exe();
            if (self.empty())
            {
                return {};
            }
            return self.parent_path() / (name + exe_suffix());
        }

        // The interrupt helper beside this daemon, by its one file name, whether or not
        // it is there -- the host then reports that path as not found.
        [[nodiscard]] std::filesystem::path interrupt_helper_sibling()
        {
            return sibling(std::string(Brand::kInterruptHelperBinaryName));
        }

        // (The case of tests/process_supervisor_test.cpp "an old path in a launch spec".) A host launched
        // with a helper path under another file name -- the old-named helper the build no longer makes -- answers
        // "<that file> not found at <path>". The daemon's error then also names the helper's one file name. Done here, not in
        // the host, so a host whose own code predates the rename is covered too. Any other reason is passed on unchanged.
        [[nodiscard]] std::string interrupt_failure_text(const std::string& reason)
        {
            const std::string stem(Brand::kInterruptHelperBinaryName);
            const std::string helper = stem + exe_suffix();
            const std::size_t at = reason.find(" not found at ");
            if (at == std::string::npos || at == 0)
            {
                return reason;
            }
            const std::string_view named = std::string_view(reason).substr(0, at);
            if (named == helper || named == stem)
            {
                return reason;
            }
            return reason + " -- the interrupt helper is " + helper + " beside " + std::string(Brand::kBinaryName) + exe_suffix() +
                "; a new launch of this session names it";
        }

        // `bytes` random bytes from the OS generator (std::random_device: RtlGenRandom on MSVC, getrandom /
        // /dev/urandom on libstdc++), as lower-case hex.
        [[nodiscard]] std::string random_hex(std::size_t bytes)
        {
            static constexpr char kHex[] = "0123456789abcdef";
            std::random_device device;
            std::string out;
            out.reserve(bytes * 2);
            while (out.size() < bytes * 2)
            {
                const unsigned value = device();
                for (int i = 0; i < 4 && out.size() < bytes * 2; ++i)
                {
                    const unsigned byte = (value >> (8 * i)) & 0xFFu;
                    out.push_back(kHex[byte >> 4]);
                    out.push_back(kHex[byte & 0xF]);
                }
            }
            return out;
        }

        // "key=value" out of a space-separated line ("" when absent).
        [[nodiscard]] std::string field_of(const std::string& line, const std::string& key)
        {
            const std::string needle = " " + key + "=";
            std::size_t at = line.find(needle);
            if (at == std::string::npos)
            {
                return {};
            }
            at += needle.size();
            const std::size_t end = line.find(' ', at);
            return line.substr(at, end == std::string::npos ? std::string::npos : end - at);
        }

        [[nodiscard]] std::optional<unsigned long long> parse_u64(const std::string& text)
        {
            if (text.empty())
            {
                return std::nullopt;
            }
            try
            {
                std::size_t used = 0;
                const unsigned long long value = std::stoull(text, &used);
                if (used != text.size())
                {
                    return std::nullopt;
                }
                return value;
            }
            catch (const std::exception&)
            {
                return std::nullopt;
            }
        }

        [[nodiscard]] Error host_error(const std::string& text) { return Error{.code = 0, .message = "agent host: " + text}; }

        [[nodiscard]] const char* refuse_reason_text(std::uint64_t reason)
        {
            switch (static_cast<AgentHost::RefuseReason>(reason))
            {
            case AgentHost::RefuseReason::bad_token: return "bad token";
            case AgentHost::RefuseReason::already_attached: return "another client is attached";
            case AgentHost::RefuseReason::version: return "protocol version";
            case AgentHost::RefuseReason::bad_offset: return "bad offset";
            case AgentHost::RefuseReason::shutting_down: return "host shutting down";
            }
            return "unknown reason";
        }

        // Kills a host this launch started and the child it reported, by exact identity -- the host through the
        // creation handle DetachedChild holds, the child by (pid, start token). Used on every launch failure after
        // the host is running, so nothing this launch started is left alive.
        void kill_launched(Platform::DetachedChild& host, long long child_pid, unsigned long long child_start)
        {
            if (child_pid > 0 && child_start != 0 && Platform::is_same_process_alive(child_pid, child_start))
            {
                (void)Platform::signal_process(child_pid, child_start, Platform::StopSignal::kill);
                (void)Platform::wait_process_gone(child_pid, child_start, std::chrono::milliseconds(5000));
            }
            (void)host.terminate(std::chrono::milliseconds(5000));
        }
    } // namespace

    // ---- scope / switch ---------------------------------------------------------------------------------------

    AgentHostLaunchScope::AgentHostLaunchScope(AgentHostLaunchKind kind, AgentHostRowWriter writer, AgentHostTokenWriter token_writer)
        : kind_(kind), writer_(std::move(writer)), token_writer_(std::move(token_writer)), previous_(t_scope)
    {
        t_scope = this;
    }

    AgentHostLaunchScope::AgentHostLaunchScope(
        AgentHostRowWriter writer, std::shared_ptr<AgentHostClient> adopted, AgentHostTokenWriter token_writer)
        : kind_(AgentHostLaunchKind::Adopt), writer_(std::move(writer)), adopted_(std::move(adopted)),
          token_writer_(std::move(token_writer)), previous_(t_scope)
    {
        t_scope = this;
    }

    AgentHostLaunchScope::~AgentHostLaunchScope() { t_scope = previous_; }

    const AgentHostLaunchScope* AgentHostLaunchScope::current() { return t_scope; }

    bool agent_host_backend_covers(AgentHostBackend backend, AgentHostLaunchKind kind)
    {
        if (kind == AgentHostLaunchKind::Adopt)
        {
            return true; // an existing host is adopted whatever the switch says
        }
        switch (backend)
        {
        case AgentHostBackend::Off: return false;
        case AgentHostBackend::New: return kind == AgentHostLaunchKind::Fresh;
        case AgentHostBackend::All: return true;
        }
        return false;
    }

    std::filesystem::path agent_host_exe_path_in(const std::filesystem::path& dir)
    {
        // Brand::kAgentHostBinaryName only; no other file beside it is ever started.
        return dir / (std::string(Brand::kAgentHostBinaryName) + exe_suffix());
    }

    std::filesystem::path agent_host_exe_path() { return agent_host_exe_path_in(sibling(std::string(Brand::kAgentHostBinaryName)).parent_path()); }

    std::string agent_host_missing_error_text()
    {
        return "agent host: " + std::string(Brand::kAgentHostBinaryName) + exe_suffix() + " not found beside " + std::string(Brand::kBinaryName) + exe_suffix();
    }

    AgentHostTestOverrides exchange_agent_host_test_overrides_for_test(AgentHostTestOverrides overrides)
    {
        std::lock_guard<std::mutex> lock(g_overrides_mutex);
        std::swap(g_overrides, overrides);
        return overrides;
    }

    // ---- the client -------------------------------------------------------------------------------------------

    struct AgentHostClient::State
    {
        std::string session_id;
        std::string pipe;
        std::string token; // in memory only (the row writer persists it); never logged
        long long host_pid = 0;
        unsigned long long host_start = 0;
        long long child_pid = 0;
        unsigned long long child_start = 0;
        AgentHostLaunchKind launch_kind = AgentHostLaunchKind::Fresh;
        AgentHostRowWriter writer;
        std::chrono::milliseconds row_retry_window = kDefaultRowRetryWindow;
        // The daemon-side control_request adapter (null: none -- console fallback only); its methods are leaf
        // calls with their own lock (SessionHarness.hpp). Guarded by `m` -- a launch sets it
        // before the reader starts, an ADOPTED client gets it later (install_control_harness, null -> adapter once,
        // never reset), so every reader/handshake/interrupt/read_output use snapshots it under `m` (adapter()).
        std::shared_ptr<SessionHarness> control_harness;
        // One observe_control_output() at a time, in stdout order -- the reader thread's batches and an
        // adopted client's install backlog. Order: observe_mutex -> m (install); never taken with `m` held.
        std::mutex observe_mutex;
        // One read_output() at a time, so the adapter's persist filter sees the stdout bytes
        // once, in order (its partial-line state). Order: read_mutex -> m; read_mutex -> the adapter's leaf lock.
        std::mutex read_mutex;
        bool filter_flushed = false;  // read_mutex: filter_persisted_output({}, true) ran (the stream ended)
        bool output_mid_line = false; // read_mutex: the last filtered bytes handed out did not end on a newline

        // `stream` is replaced only by the reader thread or the retry thread while the reader is
        // parked waiting for that run's end (retry_end under `m` orders the swap before the reader's next read),
        // under write_mutex THEN stream_mutex; the reader reads it unlocked, send() under write_mutex, and
        // cancel_stream() (abandon_input -- a writer may hold write_mutex for the whole 10 s write) under
        // stream_mutex alone. Order: write_mutex -> stream_mutex; `m` is never held while taking either.
        std::unique_ptr<Platform::LocalPipeStream> stream;
        std::mutex write_mutex; // one frame at a time on the stream (LocalPipe: one writer thread)
        std::mutex stream_mutex;
        AgentHost::FrameDecoder decoder; // reader thread (and the handshake before it) only

        // Everything below `m` guards.
        std::mutex m;
        std::condition_variable cv;
        std::string output;
        std::string error_output;
        std::uint64_t next_data_offset = 0;   // where the next DATA must start
        std::uint64_t delivered = 0;          // offset after the last byte read_output() returned
        std::uint64_t next_stderr_offset = 0; // stderr has its own offset space
        bool stderr_started = false;
        std::uint64_t ack_target = 0;         // what the reader thread should ACK next
        std::uint64_t ack_sent = 0;
        bool auto_ack = true; // off from the first explicit ack() (and from the start for an adopted client)
        std::string delimiter = std::string(kDefaultDelimiter); // record boundary for read_output
        bool output_closed = false;
        bool exited = false;
        int exit_code = 0;
        bool host_gone = false;
        AgentHostLoss loss = AgentHostLoss::None; // set with host_gone when no EXITED came first
        bool loss_reported = false;
        bool input_closed = false;
        bool input_abandoned = false; // abandon_input() -- writes refused locally, the child's stdin untouched
        int input_sends_in_flight = 0; // INPUT frames inside send() right now (abandon_input cancels them)
        bool reattaching_now = false;  // The reader thread is re-attaching (status() stays Running)
        std::uint64_t reattaches = 0;  // Successful re-attaches
        bool kill_requested = false;   // kill() ran -- a re-attach re-sends KILL on the new connection
        AgentHostTokenWriter token_writer; // Persists a re-attach's rotated token (set late for an adopted client)
        // Reader thread / handshake only, under `m`: offset after the last stdout byte handed to
        // control_harness, so a re-attach's replay never shows the adapter a byte twice.
        std::uint64_t observed_end = 0;
        std::map<std::uint64_t, std::optional<std::expected<void, std::string>>> input_replies; // id -> reply
        std::uint64_t next_request_id = 1; // 0 is CLOSE_INPUT's reply id
        std::optional<std::expected<void, std::string>> close_reply;
        bool close_waiting = false;
        std::optional<std::pair<std::uint64_t, std::string>> interrupt_reply;
        bool interrupt_waiting = false;
        std::optional<std::vector<AgentHost::ProcEntry>> procs_reply;
        bool procs_waiting = false;
        // The last PROCS_REPLY, refreshed by the reader thread every kProcsPollInterval: what job_members() reads,
        // so a caller (the drain tick, a tool path under dispatch_mutex_) never waits on the pipe.
        std::vector<AgentHost::ProcEntry> procs_cache;
        std::atomic<bool> row_persisted{false};

        // Under `m`: the stop-aware waits of the retry thread's backoff and of the canceller
        // (abandon_input and write_input notify it), the reader's wait for a retry run, and abandon's cancel state.
        std::condition_variable_any wake_cv;
        bool canceller_started = false;  // abandon_input() started `canceller` (once per client)
        int abandon_cancel_misses = 0;   // test knob (AgentHostTestOverrides::abandon_cancel_misses), counted down

        std::timed_mutex input_mutex; // whole frames, contending writers wait (bounded by their deadline)
        std::mutex control_mutex;     // one interrupt/procs/close round trip of each kind at a time

        std::jthread reader;
        std::jthread persister;
        // abandon_input()'s bounded re-cancel (started at most once, joined by the destructor).
        std::jthread canceller;

        [[nodiscard]] std::expected<void, Platform::LocalPipeError> send(FrameKind kind, std::uint64_t arg, std::string_view payload,
            std::chrono::milliseconds timeout)
        {
            const std::string bytes = AgentHost::encode_frame(kind, arg, payload);
            std::lock_guard<std::mutex> lock(write_mutex);
            if (!stream)
            {
                return std::unexpected(Platform::LocalPipeError{.closed = true, .message = "no stream"});
            }
            return stream->write_all(bytes, timeout);
        }

        // Cancels the CURRENT stream from any thread without waiting for a writer (see `stream`).
        void cancel_stream()
        {
            std::lock_guard<std::mutex> lock(stream_mutex);
            if (stream)
            {
                stream->cancel();
            }
        }

        // abandon_input()'s cancel -- cancel_stream(), unless the test knob says this one loses the race.
        void abandon_cancel()
        {
            {
                std::lock_guard<std::mutex> lock(m);
                if (abandon_cancel_misses > 0)
                {
                    --abandon_cancel_misses;
                    return;
                }
            }
            cancel_stream();
        }

        // Canceller thread: re-cancels every kAbandonCancelSlice until no INPUT frame is inside send(),
        // bounded by kAbandonCancelBound -- abandon_input() does not wait for this on the caller's thread.
        void cancel_until_writers_left(const std::stop_token& stop)
        {
            const auto deadline = std::chrono::steady_clock::now() + kAbandonCancelBound;
            for (;;)
            {
                {
                    std::unique_lock<std::mutex> lock(m);
                    if (wake_cv.wait_for(lock, stop, kAbandonCancelSlice, [&] { return input_sends_in_flight == 0; }))
                    {
                        return;
                    }
                    if (stop.stop_requested())
                    {
                        return;
                    }
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    log_line("agent-host abandon-input session=" + session_id + " -- the writer did not leave within "
                        + std::to_string(kAbandonCancelBound.count()) + " ms");
                    return;
                }
                abandon_cancel();
            }
        }

        // Reader thread only: installs `next` as the live stream and hands back the previous one.
        [[nodiscard]] std::unique_ptr<Platform::LocalPipeStream> swap_stream(std::unique_ptr<Platform::LocalPipeStream> next)
        {
            std::lock_guard<std::mutex> write_lock(write_mutex);
            std::lock_guard<std::mutex> stream_lock(stream_mutex);
            std::swap(stream, next);
            return next;
        }

        // The round trips of a connection that just ended can never be answered on it -- fail them now
        // (delivery uncertain) instead of leaving a waiter for a reply that a re-attach cannot bring back.
        void fail_pending_locked()
        {
            for (auto& [id, reply] : input_replies)
            {
                if (!reply)
                {
                    reply = std::unexpected(std::string("connection lost"));
                }
            }
            if (close_waiting && !close_reply)
            {
                close_reply = std::unexpected(std::string("connection lost"));
            }
            if (interrupt_waiting && !interrupt_reply)
            {
                interrupt_reply = std::make_pair(static_cast<std::uint64_t>(AgentHost::InterruptResultCode::failed),
                    std::string("agent host connection lost"));
            }
            if (procs_waiting && !procs_reply)
            {
                procs_reply = std::vector<AgentHost::ProcEntry>{};
            }
        }

        // The adapter as of now (null: none yet / never), copied under `m`.
        [[nodiscard]] std::shared_ptr<SessionHarness> adapter()
        {
            std::lock_guard<std::mutex> lock(m);
            return control_harness;
        }

        // Hands `observed` (collected under `m` by absorb_frame_locked, so an adapter was set then -- it is
        // never reset) to the adapter, off `m`, serialised with every other observe call (observe_mutex).
        void hand_to_adapter(const std::string& observed)
        {
            if (observed.empty())
            {
                return;
            }
            std::lock_guard<std::mutex> observe_lock(observe_mutex);
            if (const auto harness = adapter())
            {
                harness->observe_control_output(observed);
            }
        }

        // Gives a client whose reader already runs (an ADOPTED one) the control_request
        // adapter a launch gets up front. The adapter starts at the oldest byte read_output() has not handed out
        // yet -- `delivered` is always a record boundary while the stream is open, so it starts on a whole
        // line -- and sees the rest of the stream once, in order: under observe_mutex the undelivered buffer
        // [delivered, next_data_offset) goes first, and observed_end moves to next_data_offset under `m`, so the
        // reader only collects DATA after it (and its batch waits on observe_mutex until this backlog is in).
        // false = an adapter was already set (kept; never replaced).
        [[nodiscard]] bool install_control_harness(std::shared_ptr<SessionHarness> harness)
        {
            if (!harness)
            {
                return false;
            }
            std::lock_guard<std::mutex> observe_lock(observe_mutex);
            std::string backlog;
            {
                std::lock_guard<std::mutex> lock(m);
                if (control_harness)
                {
                    return false;
                }
                control_harness = harness;
                backlog = output;
                observed_end = std::max(observed_end, next_data_offset);
            }
            if (!backlog.empty())
            {
                harness->observe_control_output(backlog);
            }
            return true;
        }

        // One decoded frame as the reader takes it, `m` held: DATA past observed_end is appended to `observed`
        // (the control adapter's input, handed over off every lock by the caller), then handle_frame_locked.
        void absorb_frame_locked(AgentHost::Frame& frame, std::string& observed)
        {
            if (control_harness && frame.kind == FrameKind::data)
            {
                const std::uint64_t end = frame.arg + frame.payload.size();
                if (end > observed_end)
                {
                    const std::size_t skip = observed_end > frame.arg ? static_cast<std::size_t>(observed_end - frame.arg) : 0;
                    observed.append(frame.payload, skip, std::string::npos);
                    observed_end = end;
                }
            }
            handle_frame_locked(frame);
        }

        void mark_gone_locked(const std::string& why)
        {
            if (host_gone)
            {
                return;
            }
            host_gone = true;
            if (!exited)
            {
                exit_code = -1; // the host died under us, the exit code is unknown
            }
            output_closed = true;
            log_line("agent-host connection lost session=" + session_id + " hostPid=" + std::to_string(host_pid) + " reason=" + why);
        }

        // One decoded frame, `m` held.
        void handle_frame_locked(AgentHost::Frame& frame)
        {
            switch (frame.kind)
            {
            case FrameKind::data:
                if (frame.arg != next_data_offset)
                {
                    log_line("agent-host data gap session=" + session_id + " expected=" + std::to_string(next_data_offset)
                        + " got=" + std::to_string(frame.arg));
                }
                output += frame.payload;
                next_data_offset = frame.arg + frame.payload.size();
                break;
            case FrameKind::stderr_data:
                if (!stderr_started)
                {
                    stderr_started = true;
                    next_stderr_offset = frame.arg;
                }
                // A re-attach's READ serves stderr from its base again -- keep only what is new.
                if (const std::uint64_t end = frame.arg + frame.payload.size(); end > next_stderr_offset)
                {
                    const std::size_t skip = next_stderr_offset > frame.arg ? static_cast<std::size_t>(next_stderr_offset - frame.arg) : 0;
                    error_output.append(frame.payload, skip, std::string::npos);
                    next_stderr_offset = end;
                }
                break;
            case FrameKind::output_closed: output_closed = true; break;
            case FrameKind::exited:
                exited = true;
                output_closed = true;
                exit_code = static_cast<int>(static_cast<std::uint32_t>(frame.arg));
                break;
            case FrameKind::input_ok:
            case FrameKind::input_fail:
            {
                std::expected<void, std::string> reply = {};
                if (frame.kind == FrameKind::input_fail)
                {
                    reply = std::unexpected(frame.payload.empty() ? std::string("failed") : frame.payload);
                }
                if (frame.arg == 0)
                {
                    if (close_waiting)
                    {
                        close_reply = std::move(reply);
                    }
                }
                else if (auto it = input_replies.find(frame.arg); it != input_replies.end())
                {
                    it->second = std::move(reply);
                }
                break;
            }
            case FrameKind::interrupt_result:
                if (interrupt_waiting)
                {
                    interrupt_reply = std::make_pair(frame.arg, frame.payload);
                }
                break;
            case FrameKind::procs_reply:
            {
                auto decoded = AgentHost::decode_procs(frame.payload, frame.arg);
                if (decoded)
                {
                    procs_cache = *decoded;
                }
                if (procs_waiting)
                {
                    procs_reply = decoded.value_or(std::vector<AgentHost::ProcEntry>{});
                }
                break;
            }
            case FrameKind::refused:
                log_line("agent-host refused session=" + session_id + " reason=" + refuse_reason_text(frame.arg));
                break;
            default: break; // STATUS_REPLY / ROTATED / WELCOME after the handshake: nothing waits on them here
            }
        }

        void reader_loop(const std::stop_token& stop)
        {
            std::string buffer(64 * 1024, '\0');
            auto next_procs_poll = std::chrono::steady_clock::now();
            while (!stop.stop_requested())
            {
                if (std::chrono::steady_clock::now() >= next_procs_poll)
                {
                    next_procs_poll = std::chrono::steady_clock::now() + kProcsPollInterval;
                    (void)send(FrameKind::procs, 0, {}, std::chrono::milliseconds(2000));
                }
                // ACKs ride the reader thread, so read_output() (often called under a caller's lock) never writes.
                std::uint64_t to_ack = 0;
                {
                    std::lock_guard<std::mutex> lock(m);
                    if (!host_gone && ack_target > ack_sent)
                    {
                        to_ack = ack_target;
                    }
                }
                if (to_ack != 0)
                {
                    if (send(FrameKind::ack, to_ack, {}, std::chrono::milliseconds(2000)))
                    {
                        std::lock_guard<std::mutex> lock(m);
                        ack_sent = std::max(ack_sent, to_ack);
                    }
                }
                const auto result = stream->read_some(buffer.data(), buffer.size(), kReadPoll);
                if (result.status == Platform::LocalPipeStream::ReadStatus::timeout)
                {
                    continue;
                }
                if (result.status != Platform::LocalPipeStream::ReadStatus::data)
                {
                    if (connection_ended(stop, result.status == Platform::LocalPipeStream::ReadStatus::closed
                                ? std::string("closed")
                                : "read-error " + std::to_string(result.os_error)))
                    {
                        continue; // re-attached -- the loop goes on over the new stream
                    }
                    return;
                }
                bool malformed = false;
                std::string observed; // this batch's DATA bytes, in order, for the control adapter
                {
                    std::lock_guard<std::mutex> lock(m);
                    decoder.feed(std::string_view(buffer.data(), result.bytes));
                    while (auto event = decoder.next())
                    {
                        if (event->type != AgentHost::DecodeEvent::Type::frame)
                        {
                            malformed = true;
                            break;
                        }
                        absorb_frame_locked(event->frame, observed);
                    }
                    cv.notify_all();
                }
                // The in-process reader's contract (SessionHarness::observe_control_output) -- every stdout
                // byte exactly once, in order, on this one thread, with no lock of ours held (a leaf call).
                hand_to_adapter(observed);
                if (malformed)
                {
                    if (connection_ended(stop, "malformed-frame"))
                    {
                        continue;
                    }
                    return;
                }
            }
        }

        // ---- The adopt handshake, shared by attach() and the in-process re-attach -------------------

        struct HandshakeRequest
        {
            std::string label;            // "adopt" | "reattach" (log lines)
            std::string hello_token;      // never logged
            std::uint64_t read_offset = 0; // where the replay starts
            bool expect_identity = false; // re-attach: WELCOME must name the host and child this client already has
            bool crash_after_rotate = false;
            std::function<std::expected<void, Error>(const std::string& new_token)> persist_token; // may be empty
            std::function<void(std::uint64_t offset)> prepare_read; // under `m`, right before each READ is sent
            std::chrono::milliseconds reply_timeout{};
            std::chrono::milliseconds first_replay_timeout{};
            const std::stop_token* stop = nullptr; // re-attach: the reader's (the destructor joins it)
        };
        struct HandshakeResult
        {
            AgentHostHello hello = AgentHostHello::RefusedOther;
            std::string message; // why, when not Welcome
            std::uint64_t attached_pid = 0;
            AgentHost::HostStatus welcome;
            std::uint64_t spool_end = 0;
            std::uint64_t read_offset = 0;
            bool token_persisted = false;
        };

        // The HELLO / ROTATE / READ handshake on `conn` + `decoder` -- a connection that is NOT this state's live `stream` (attach:
        // no reader thread yet; re-attach: the reader thread itself, before it installs `conn`), so no other thread
        // can put a frame between HELLO and READ. HELLO(token) -> WELCOME | REFUSED -> ROTATE -> ROTATED -> persist
        // the new token (rotate first, persist second: the host keeps the previous token valid until the next
        // ROTATE) -> READ(offset), REFUSED(4) -> READ(spool end), a logged gap. Frames before the awaited one are
        // absorbed as the reader would; DATA the adapter has not seen is handed to it before returning (on this
        // thread, before the reader reads again: stdout order holds). Never kills anything; on failure the caller
        // just drops `conn` (the host keeps the child).
        [[nodiscard]] HandshakeResult handshake(Platform::LocalPipeStream& conn, const HandshakeRequest& request)
        {
            std::string observed;
            HandshakeResult result = run_handshake(conn, request, observed);
            hand_to_adapter(observed);
            return result;
        }

        [[nodiscard]] HandshakeResult run_handshake(Platform::LocalPipeStream& conn, const HandshakeRequest& request, std::string& observed)
        {
            HandshakeResult result;
            const std::string who = "session=" + session_id;
            const auto fail = [&](AgentHostHello hello, std::string message) {
                result.hello = hello;
                result.message = std::move(message);
                return result;
            };
            const auto send_on = [&](FrameKind kind, std::uint64_t arg, std::string_view payload) {
                return conn.write_all(AgentHost::encode_frame(kind, arg, payload), kFrameWriteTimeout).has_value();
            };
            std::string buffer(64 * 1024, '\0');
            const auto await = [&](const std::function<bool(const AgentHost::Frame&)>& wanted,
                                   std::chrono::milliseconds timeout) -> std::optional<AgentHost::Frame> {
                const auto deadline = std::chrono::steady_clock::now() + timeout;
                for (;;)
                {
                    while (auto event = decoder.next())
                    {
                        if (event->type != AgentHost::DecodeEvent::Type::frame)
                        {
                            return std::nullopt;
                        }
                        if (wanted(event->frame))
                        {
                            return std::move(event->frame);
                        }
                        std::lock_guard<std::mutex> lock(m);
                        absorb_frame_locked(event->frame, observed);
                    }
                    if (std::chrono::steady_clock::now() >= deadline || (request.stop != nullptr && request.stop->stop_requested()))
                    {
                        return std::nullopt;
                    }
                    const auto got = conn.read_some(buffer.data(), buffer.size(), kReadPoll);
                    if (got.status == Platform::LocalPipeStream::ReadStatus::data)
                    {
                        decoder.feed(std::string_view(buffer.data(), got.bytes));
                    }
                    else if (got.status != Platform::LocalPipeStream::ReadStatus::timeout)
                    {
                        return std::nullopt;
                    }
                }
            };

            // HELLO.
            if (!send_on(FrameKind::hello, AgentHost::kProtocolVersion,
                    AgentHost::encode_hello({static_cast<std::uint64_t>(Platform::current_pid()), request.hello_token})))
            {
                return fail(AgentHostHello::RefusedOther, "HELLO could not be sent");
            }
            auto answer = await([](const AgentHost::Frame& f) { return f.kind == FrameKind::welcome || f.kind == FrameKind::refused; },
                request.reply_timeout);
            if (!answer)
            {
                return fail(AgentHostHello::RefusedOther,
                    "no WELCOME within " + std::to_string(request.reply_timeout.count() / 1000) + " s");
            }
            if (answer->kind == FrameKind::refused)
            {
                const auto reason = static_cast<AgentHost::RefuseReason>(answer->arg);
                if (reason == AgentHost::RefuseReason::bad_token)
                {
                    log_line("agent-host " + request.label + " refused " + who + " reason=token ("
                        + (request.expect_identity ? "left alone" : "foreign host, left alone") + ") token=<redacted>");
                    return fail(AgentHostHello::RefusedToken, "refused at HELLO: bad token");
                }
                if (reason == AgentHost::RefuseReason::already_attached)
                {
                    result.attached_pid = AgentHost::decode_attached_pid(answer->payload).value_or(0);
                    log_line("agent-host " + request.label + " refused " + who + " reason=attached pid=" + std::to_string(result.attached_pid));
                    return fail(AgentHostHello::RefusedAttached, "refused at HELLO: another client is attached");
                }
                log_line("agent-host " + request.label + " refused " + who + " reason=" + refuse_reason_text(answer->arg));
                return fail(AgentHostHello::RefusedOther, std::string("refused at HELLO: ") + refuse_reason_text(answer->arg));
            }
            const auto welcome = AgentHost::decode_host_status(answer->payload);
            if (!welcome)
            {
                return fail(AgentHostHello::RefusedOther, "malformed WELCOME");
            }
            if (request.expect_identity)
            {
                if (static_cast<long long>(welcome->host_pid) != host_pid || welcome->host_start != host_start
                    || static_cast<long long>(welcome->child_pid) != child_pid || welcome->child_start != child_start)
                {
                    return fail(AgentHostHello::RefusedOther, "WELCOME names another host or child (hostPid="
                        + std::to_string(welcome->host_pid) + " childPid=" + std::to_string(welcome->child_pid) + ")");
                }
            }
            else
            {
                host_pid = static_cast<long long>(welcome->host_pid);
                host_start = welcome->host_start;
                child_pid = static_cast<long long>(welcome->child_pid);
                child_start = welcome->child_start;
            }
            result.welcome = *welcome;
            result.spool_end = answer->arg;

            // ROTATE -> ROTATED, THEN persist.
            const std::string new_token = random_hex(32);
            if (!send_on(FrameKind::rotate, 0, new_token))
            {
                return fail(AgentHostHello::RefusedOther, "ROTATE could not be sent");
            }
            if (!await([](const AgentHost::Frame& f) { return f.kind == FrameKind::rotated; }, request.reply_timeout))
            {
                return fail(AgentHostHello::RefusedOther, "no ROTATED within " + std::to_string(request.reply_timeout.count() / 1000) + " s");
            }
            if (request.crash_after_rotate)
            {
                log_line("agent-host " + request.label + " test-crash-after-rotate " + who + " token=<redacted>");
                return fail(AgentHostHello::RefusedOther, "test: crash injected between ROTATED and the row write");
            }
            {
                std::lock_guard<std::mutex> lock(m);
                token = new_token;
            }
            if (request.persist_token)
            {
                if (auto persisted = request.persist_token(new_token); persisted)
                {
                    result.token_persisted = true;
                }
                else
                {
                    log_line("agent-host " + request.label + " token-persist-failed " + who
                        + " (the host still accepts the row's token) message=" + persisted.error().message);
                }
            }

            // READ(offset). The client's offsets are absolute from there.
            std::uint64_t read_offset = request.read_offset;
            {
                std::lock_guard<std::mutex> lock(m);
                request.prepare_read(read_offset);
            }
            if (!send_on(FrameKind::read, read_offset, {}))
            {
                return fail(AgentHostHello::RefusedOther, "READ could not be sent");
            }
            if (read_offset != result.spool_end || welcome->exited)
            {
                // Something must come back (DATA, EXITED or OUTPUT_CLOSED) -- or REFUSED(4) for a cursor that is not a
                // record boundary (a pre-H3 row). Then the replay restarts at WELCOME's spool end, a logged gap.
                auto first = await(
                    [](const AgentHost::Frame& f) {
                        return f.kind == FrameKind::data || f.kind == FrameKind::exited || f.kind == FrameKind::output_closed
                            || f.kind == FrameKind::refused;
                    },
                    request.first_replay_timeout);
                if (first && first->kind == FrameKind::refused)
                {
                    log_line("agent-host " + request.label + " replay-offset-refused " + who + " offset=" + std::to_string(read_offset)
                        + " spoolEnd=" + std::to_string(result.spool_end) + " -- replaying from the spool end (gap of "
                        + std::to_string(result.spool_end - std::min(result.spool_end, read_offset)) + " bytes)");
                    read_offset = result.spool_end;
                    {
                        std::lock_guard<std::mutex> lock(m);
                        request.prepare_read(read_offset);
                    }
                    if (!send_on(FrameKind::read, read_offset, {}))
                    {
                        return fail(AgentHostHello::RefusedOther, "READ could not be sent");
                    }
                }
                else if (first)
                {
                    std::lock_guard<std::mutex> lock(m);
                    absorb_frame_locked(*first, observed);
                }
            }
            result.read_offset = read_offset;
            result.hello = AgentHostHello::Welcome;
            return result;
        }

        enum class ReattachEnd
        {
            Resumed,   // the reader goes on over a new connection
            HostDead,  // the host died during the attempts (row J)
            GaveUp,    // every try failed, the host still alive
            Abandoned, // abandon_input() (daemon teardown) or the destructor's stop: no re-attach now
        };

        // The dedicated retry thread (see the header). Started only by the reader thread
        // (reattach() below), at most one run at a time -- the reader joins the previous run before it starts the
        // next and the destructor joins it after the reader -- so no other thread ever touches the jthread object.
        std::jthread retry;
        std::optional<ReattachEnd> retry_end; // under `m`: the current run's outcome, published once

        // See the header: the reader thread, after a non-EXITED connection end with the host alive.
        // Closes the lost connection, starts the tries on the retry thread and parks until that run ends
        // (or the reader is stopped: the destructor, which joins `retry` after this thread).
        [[nodiscard]] ReattachEnd reattach(const std::stop_token& stop, const std::string& why, int tries, std::chrono::milliseconds backoff)
        {
            {
                std::lock_guard<std::mutex> lock(m);
                reattaching_now = true;
                fail_pending_locked();
                retry_end.reset();
            }
            cv.notify_all();
            // Close the lost connection now (cancel + destroy the handle): the host drops this client at the break,
            // otherwise the next HELLO is REFUSED(2). Cancelled FIRST (stream_mutex only), so a sender still inside
            // a write on it (it holds write_mutex) returns at once instead of holding up the swap for its bound.
            // Senders see "no stream" until a new one is installed.
            cancel_stream();
            if (auto old = swap_stream(nullptr); old)
            {
                old->cancel();
            }
            log_line("agent-host connection lost session=" + session_id + " hostPid=" + std::to_string(host_pid) + " reason=" + why
                + " host=alive -- re-attaching (up to " + std::to_string(tries) + " tries, retry thread)");
            if (retry.joinable())
            {
                retry.join(); // the previous run already published its end (this thread consumed it): immediate
            }
            // The reader's own stop token: the destructor's request_stop() on the reader wakes the run's backoff
            // and every stop-aware wait of its handshake.
            retry = std::jthread([this, stop, tries, backoff](std::stop_token) {
                const ReattachEnd end = reattach_attempts(stop, tries, backoff);
                {
                    std::lock_guard<std::mutex> lock(m);
                    retry_end = end;
                }
                wake_cv.notify_all();
            });
            std::unique_lock<std::mutex> lock(m);
            (void)wake_cv.wait(lock, stop, [&] { return retry_end.has_value(); });
            if (!retry_end)
            {
                return ReattachEnd::Abandoned; // the reader is being stopped; the run sees the same token
            }
            return *retry_end;
        }

        // Retry thread: the bounded tries. The reader is parked meanwhile, so `decoder` is this thread's.
        [[nodiscard]] ReattachEnd reattach_attempts(const std::stop_token& stop, int tries, std::chrono::milliseconds backoff)
        {
            const AgentHostTestOverrides overrides = current_overrides();
            ReattachEnd end = ReattachEnd::GaveUp;
            std::string last = "not tried";
            auto delay = backoff;
            int attempt = 1;
            for (; attempt <= tries; ++attempt)
            {
                {
                    // Woken early by abandon_input() (daemon teardown) and by the reader's stop.
                    std::unique_lock<std::mutex> lock(m);
                    (void)wake_cv.wait_for(lock, stop, delay, [&] { return input_abandoned; });
                }
                delay = std::min(delay * 2, kReattachBackoffCap);
                bool abandoned = false;
                std::uint64_t from = 0;
                std::string hello_token;
                {
                    std::lock_guard<std::mutex> lock(m);
                    abandoned = input_abandoned;
                    from = delivered;
                    hello_token = overrides.hello_token.value_or(token);
                }
                if (abandoned || stop.stop_requested())
                {
                    end = ReattachEnd::Abandoned;
                    last = abandoned ? "input abandoned (daemon teardown)" : "client shutting down";
                    break;
                }
                if (!Platform::is_same_process_alive(host_pid, host_start))
                {
                    end = ReattachEnd::HostDead;
                    last = "host gone";
                    break;
                }
                auto connected = Platform::connect_local_pipe(pipe, kReattachConnectTimeout);
                if (!connected)
                {
                    last = "connect failed: " + connected.error().message;
                    log_line("agent-host reattach attempt session=" + session_id + " attempt=" + std::to_string(attempt) + "/"
                        + std::to_string(tries) + " hello=unreachable message=" + connected.error().message);
                    continue;
                }
                decoder = AgentHost::FrameDecoder{};
                HandshakeRequest request;
                request.label = "reattach";
                request.hello_token = std::move(hello_token);
                request.read_offset = from;
                request.expect_identity = true;
                request.persist_token = [this](const std::string& new_token) -> std::expected<void, Error> {
                    AgentHostTokenWriter writer_copy;
                    {
                        std::lock_guard<std::mutex> lock(m);
                        writer_copy = token_writer;
                    }
                    if (!writer_copy)
                    {
                        return std::unexpected(Error{.code = 0, .message = "no token writer (a registry without a write queue)"});
                    }
                    auto written = writer_copy(session_id, pipe, new_token);
                    if (!written)
                    {
                        return std::unexpected(written.error());
                    }
                    if (!*written)
                    {
                        return std::unexpected(Error{.code = 0, .message = "the row no longer names this host"});
                    }
                    return {};
                };
                // Bytes received past delivered_offset() but not handed out are dropped and replayed: the host
                // retains everything >= the last ACK, and every ACK is <= delivered.
                request.prepare_read = [this](std::uint64_t offset) {
                    output.clear();
                    next_data_offset = offset;
                    delivered = std::max(delivered, offset);
                };
                request.reply_timeout = kReattachReplyTimeout;
                request.first_replay_timeout = kReattachFirstReplayTimeout;
                request.stop = &stop;
                const HandshakeResult result = handshake(**connected, request);
                if (result.hello != AgentHostHello::Welcome)
                {
                    last = std::string(agent_host_hello_name(result.hello)) + ": " + result.message;
                    log_line("agent-host reattach attempt session=" + session_id + " attempt=" + std::to_string(attempt) + "/"
                        + std::to_string(tries) + " hello=" + std::string(agent_host_hello_name(result.hello)) + " message=" + result.message);
                    continue; // `connected` closes here: the host keeps the child
                }
                (void)swap_stream(std::move(*connected));
                bool kill_again = false;
                {
                    std::lock_guard<std::mutex> lock(m);
                    reattaching_now = false;
                    ++reattaches;
                    kill_again = kill_requested;
                }
                cv.notify_all();
                log_line("agent-host reattached session=" + session_id + " hostPid=" + std::to_string(host_pid) + " childPid="
                    + std::to_string(child_pid) + " attempt=" + std::to_string(attempt) + " readOffset=" + std::to_string(result.read_offset)
                    + " spoolEnd=" + std::to_string(result.spool_end) + " exited=" + (result.welcome.exited ? "1" : "0")
                    + " tokenPersisted=" + (result.token_persisted ? "1" : "0") + " token=<redacted>");
                if (kill_again)
                {
                    log_line("agent-host kill session=" + session_id + " hostPid=" + std::to_string(host_pid) + " (re-sent after re-attach)");
                    (void)send(FrameKind::kill, 0, {}, kFrameWriteTimeout);
                }
                return ReattachEnd::Resumed;
            }
            // reattaching_now stays set until the reader publishes the classified loss (connection_ended),
            // so neither agent_host_session_awaiting_host() nor the hostState reads "attached" during the settle.
            log_line("agent-host reattach gave up session=" + session_id + " hostPid=" + std::to_string(host_pid) + " tries="
                + std::to_string(std::min(attempt, tries)) + "/" + std::to_string(tries) + " last=" + last
                + (end == ReattachEnd::GaveUp ? " -- host alive: the row stays running, the next daemon start adopts it" : ""));
            return end;
        }

        // The connection ended. After an EXITED that is the host's normal exit. Without
        // one and with the host alive, re-attach (true = resumed: the reader goes on). Otherwise tell a dead host
        // (row J) from a live one by its (pid, start token), waiting up to kHostLossSettle -- on this reader thread,
        // holding no lock, stop-aware (the destructor joins this thread) -- then publish both facts at once, so
        // nobody reads "gone" before the loss is classified.
        [[nodiscard]] bool connection_ended(const std::stop_token& stop, const std::string& why)
        {
            bool exited_first = false;
            bool abandoned = false;
            {
                std::lock_guard<std::mutex> lock(m);
                exited_first = exited;
                abandoned = input_abandoned;
            }
            bool dead_during_reattach = false;
            if (!exited_first && !abandoned && !stop.stop_requested() && Platform::is_same_process_alive(host_pid, host_start))
            {
                const AgentHostTestOverrides overrides = current_overrides();
                const int tries = overrides.reattach_tries.value_or(kReattachTries);
                if (tries > 0)
                {
                    const ReattachEnd end = reattach(stop, why, tries, overrides.reattach_backoff.value_or(kReattachBackoff));
                    if (end == ReattachEnd::Resumed)
                    {
                        return true;
                    }
                    dead_during_reattach = end == ReattachEnd::HostDead;
                }
            }
            AgentHostLoss classified = AgentHostLoss::None;
            if (dead_during_reattach)
            {
                classified = AgentHostLoss::HostDead;
            }
            else if (!exited_first)
            {
                classified = AgentHostLoss::HostAlive;
                const auto deadline = std::chrono::steady_clock::now() + kHostLossSettle;
                while (true)
                {
                    if (!Platform::is_same_process_alive(host_pid, host_start))
                    {
                        classified = AgentHostLoss::HostDead;
                        break;
                    }
                    if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline)
                    {
                        break;
                    }
                    std::this_thread::sleep_for(kHostLossPoll);
                }
            }
            std::lock_guard<std::mutex> lock(m);
            if (!exited)
            {
                loss = classified;
            }
            reattaching_now = false; // Cleared with the published loss (see reattach_attempts)
            mark_gone_locked(why + (loss == AgentHostLoss::HostDead ? " host=dead" : loss == AgentHostLoss::HostAlive ? " host=alive" : ""));
            cv.notify_all();
            return false;
        }

        void persist_loop(const std::stop_token& stop, AgentHostRow row)
        {
            const auto deadline = std::chrono::steady_clock::now() + row_retry_window;
            std::mutex sleep_mutex;
            std::condition_variable_any sleep_cv;
            bool logged_error = false;
            while (!stop.stop_requested())
            {
                auto written = writer(session_id, row);
                if (written && *written)
                {
                    row_persisted.store(true);
                    return;
                }
                if (!written && !logged_error)
                {
                    logged_error = true;
                    log_line("agent-host row write failed session=" + session_id + " (retrying) message=" + written.error().message);
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    log_line("agent-host row not written session=" + session_id + " hostPid=" + std::to_string(host_pid)
                        + " reason=" + (written ? "no-session-row-within-window" : "write-failed-within-window"));
                    return;
                }
                std::unique_lock<std::mutex> lock(sleep_mutex);
                sleep_cv.wait_for(lock, stop, kRowRetryInterval, [] { return false; });
            }
        }
    };

    AgentHostClient::AgentHostClient(std::unique_ptr<State> state) : state_(std::move(state)) {}

    std::expected<std::shared_ptr<AgentHostClient>, Error> AgentHostClient::launch(const LaunchRequest& request)
    {
        if (request.kind == AgentHostLaunchKind::Adopt)
        {
            // AgentSessionRegistry::adopt_host's scope carries the client attach() already connected; nothing
            // is started here.
            const AgentHostLaunchScope* scope = AgentHostLaunchScope::current();
            if (scope == nullptr || scope->kind() != AgentHostLaunchKind::Adopt || !scope->adopted())
            {
                return std::unexpected(host_error("adopt without an attached client"));
            }
            if (scope->adopted()->state_->session_id != request.session_id)
            {
                return std::unexpected(host_error("adopt: the attached client belongs to session " + scope->adopted()->state_->session_id));
            }
            // The registry's token writer, for this adopted client's own in-process re-attach. Its reader
            // thread already runs, so under `m` (the re-attach copies it under `m`).
            if (scope->token_writer())
            {
                State& adopted = *scope->adopted()->state_;
                std::lock_guard<std::mutex> lock(adopted.m);
                adopted.token_writer = scope->token_writer();
            }
            // The same control_request adapter a launch gets (an explicit adapter wins, else
            // the legacy flag selects a fresh Claude one), so an adopted session's interrupt uses control_request
            // before the host's console helper, exactly like the session it was before the daemon restarted.
            if (auto harness = request.control_harness
                    ? request.control_harness
                    : (request.supports_control_request_interrupt ? make_claude_session_harness() : nullptr))
            {
                const bool installed = scope->adopted()->state_->install_control_harness(std::move(harness));
                log_line("agent-host adopt control-adapter session=" + request.session_id + " installed=" + (installed ? "1" : "0 (already set)"));
            }
            return scope->adopted();
        }
        const AgentHostTestOverrides overrides = current_overrides();
        const std::filesystem::path host_exe = overrides.host_exe.value_or(agent_host_exe_path());
        std::error_code exists_ec;
        if (host_exe.empty() || !std::filesystem::is_regular_file(host_exe, exists_ec))
        {
            log_line("agent-host launch failed session=" + request.session_id + " reason=host-exe-missing");
            return std::unexpected(Error{.code = 0, .message = agent_host_missing_error_text()});
        }

        const std::filesystem::path spool_dir = kaarne_home_dir() / "agent-spool";
        if (const std::error_code ec = Platform::ensure_private_dir(spool_dir); ec)
        {
            return std::unexpected(host_error("spool directory: " + ec.message()));
        }

        auto state = std::make_unique<State>();
        state->session_id = request.session_id;
        state->launch_kind = request.kind;
        state->delimiter = request.delimiter.empty() ? std::string(kDefaultDelimiter) : request.delimiter;
        state->writer = request.writer;
        state->row_retry_window = overrides.row_retry_window.value_or(kDefaultRowRetryWindow);
        // AgentProcess::spawn calls this on the thread that opened the launch scope (select_agent_host_launch).
        if (const AgentHostLaunchScope* scope = AgentHostLaunchScope::current(); scope != nullptr)
        {
            state->token_writer = scope->token_writer();
        }
        // AgentProcess::spawn's own rule -- an explicit adapter wins, else the legacy flag selects a fresh
        // Claude adapter (never shared across processes).
        state->control_harness = request.control_harness
            ? request.control_harness
            : (request.supports_control_request_interrupt ? make_claude_session_harness() : nullptr);
        state->token = random_hex(32);
        const std::string nonce = random_hex(8);
        // One pure function decides the endpoint (Windows pipe unchanged; POSIX <sid>-<nonce>.sock under the
        // spool dir, else a hashed name under a short runtime dir so a long KAARNE_HOME cannot overflow sun_path).
        auto endpoint = AgentHost::compute_host_endpoint(spool_dir, short_runtime_dir(), request.session_id, nonce);
        if (!endpoint)
        {
            log_line("agent-host launch failed session=" + request.session_id + " reason=endpoint message=" + endpoint.error());
            return std::unexpected(host_error(endpoint.error()));
        }
        state->pipe = *endpoint;
        if (AgentHost::native_endpoint_kind() == AgentHost::EndpointKind::posix_socket)
        {
            if (const std::error_code ec = Platform::ensure_private_dir(std::filesystem::path(state->pipe).parent_path()); ec)
            {
                return std::unexpected(host_error("socket directory: " + ec.message()));
            }
        }

        // The columns BEFORE the spawn when the row exists (a restart), so a daemon death right after the
        // spawn still finds the host. A fresh launch has no row yet: written after READY by the retry below.
        AgentHostRow row{.host_pid = std::nullopt, .host_start_time = std::nullopt, .host_pipe = state->pipe, .host_token = state->token,
            .host_acked_offset = 0};
        bool row_before = false;
        if (state->writer)
        {
            auto written = state->writer(request.session_id, row);
            if (!written)
            {
                return std::unexpected(host_error("could not record the host on the session row: " + written.error().message));
            }
            row_before = *written;
        }
        const auto clear_row = [&] {
            if (state->writer && row_before)
            {
                (void)state->writer(request.session_id, std::nullopt);
            }
        };

        AgentHost::LaunchSpec spec;
        spec.session_id = request.session_id;
        spec.token = state->token;
        spec.pipe = state->pipe;
        spec.spool_dir = spool_dir;
        spec.delimiter = request.delimiter.empty() ? std::string("\n") : request.delimiter;
        spec.command = request.command;
        spec.supports_control_request_interrupt = request.supports_control_request_interrupt;
        spec.interrupt_helper = overrides.interrupt_helper.value_or(interrupt_helper_sibling()).string();
        // The host's retention limits come from env > config.json > default, range-checked;
        // a refused value is logged and the next tier decides (the host's own start line shows what it got).
        const AgentHostLimitResolution idle_ttl = resolve_agent_host_idle_ttl_hours();
        const AgentHostLimitResolution spool_cap = resolve_agent_host_spool_cap_mb();
        for (const auto* limit : {&idle_ttl, &spool_cap})
        {
            for (const std::string& refusal : limit->refused)
            {
                log_line("agent-host launch limit session=" + request.session_id + " " + refusal);
            }
        }
        spec.idle_ttl_seconds = static_cast<std::uint64_t>(idle_ttl.value) * 3600ULL;
        spec.spool_cap_bytes = static_cast<std::uint64_t>(spool_cap.value) * 1024ULL * 1024ULL;
        const std::string spec_json = AgentHost::launch_spec_to_json(spec);
        spec.token.clear();

        Platform::CommandSpec host_command;
        host_command.program = Platform::CommandArg(host_exe.string());
        for (const auto& arg : overrides.host_args)
        {
            host_command.args.emplace_back(arg);
        }
        host_command.cwd = spool_dir; // never the session's worktree: a host's cwd must not pin a directory someone deletes
        // The host -- and so the harness it starts, which inherits its desktop -- on
        // the daemon's private agents desktop, exactly like a direct agent-session spawn (empty = inherit, as before).
        host_command.desktop = agent_desktop_for_spawn();
        auto launched = Platform::DetachedChild::launch(host_command, spec_json, kSpecWriteTimeout);
        if (!launched)
        {
            clear_row();
            log_line("agent-host launch failed session=" + request.session_id + " reason=spawn message=" + launched.error());
            return std::unexpected(host_error("could not start " + std::string(Brand::kAgentHostBinaryName) + ": " + launched.error()));
        }
        Platform::DetachedChild& host = **launched;

        std::string line;
        const auto ready_timeout = overrides.ready_timeout.value_or(kDefaultReadyTimeout);
        const auto line_status = host.read_line(ready_timeout, line);
        host.close_stdout();
        if (line_status == Platform::DetachedChild::LineStatus::timeout)
        {
            kill_launched(host, 0, 0);
            clear_row();
            log_line("agent-host launch failed session=" + request.session_id + " hostPid=" + std::to_string(host.pid())
                + " reason=no-ready-timeout (host killed)");
            return std::unexpected(host_error("no READY from " + std::string(Brand::kAgentHostBinaryName) + " within "
                + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(ready_timeout).count()) + " ms (host killed)"));
        }
        if (!line.starts_with("READY "))
        {
            kill_launched(host, 0, 0);
            clear_row();
            const std::string reason = line.starts_with("FAIL ") ? line.substr(5)
                                     : line.empty()               ? std::string("exited without a READY line")
                                                                  : "unexpected first line: " + line.substr(0, 200);
            log_line("agent-host launch failed session=" + request.session_id + " hostPid=" + std::to_string(host.pid()) + " reason=" + reason);
            return std::unexpected(host_error("launch failed: " + reason));
        }
        const auto host_pid = parse_u64(field_of(line, "hostPid"));
        const auto host_start = parse_u64(field_of(line, "hostStartTime"));
        const auto child_pid = parse_u64(field_of(line, "childPid"));
        const auto child_start = parse_u64(field_of(line, "childStartTime"));
        if (!host_pid || !host_start || !child_pid || !child_start || static_cast<long long>(*host_pid) != host.pid())
        {
            kill_launched(host, child_pid ? static_cast<long long>(*child_pid) : 0, child_start.value_or(0));
            clear_row();
            return std::unexpected(host_error("malformed READY line"));
        }
        state->host_pid = static_cast<long long>(*host_pid);
        state->host_start = *host_start;
        state->child_pid = static_cast<long long>(*child_pid);
        state->child_start = *child_start;

        const auto fail_attached = [&](const std::string& reason) -> std::unexpected<Error> {
            kill_launched(host, state->child_pid, state->child_start);
            clear_row();
            log_line("agent-host launch failed session=" + request.session_id + " hostPid=" + std::to_string(state->host_pid)
                + " childPid=" + std::to_string(state->child_pid) + " reason=" + reason + " (host and child killed)");
            return std::unexpected(host_error(reason));
        };

        auto stream = Platform::connect_local_pipe(state->pipe, kConnectTimeout);
        if (!stream)
        {
            return fail_attached("connect failed: " + stream.error().message);
        }
        state->stream = std::move(*stream);

        // HELLO -> WELCOME | REFUSED, synchronously on this thread.
        const std::string hello_token = overrides.hello_token.value_or(state->token);
        if (!state->send(FrameKind::hello, AgentHost::kProtocolVersion,
                AgentHost::encode_hello({static_cast<std::uint64_t>(Platform::current_pid()), hello_token}), kFrameWriteTimeout))
        {
            return fail_attached("HELLO could not be sent");
        }
        std::optional<AgentHost::Frame> answer;
        {
            const auto deadline = std::chrono::steady_clock::now() + kHelloTimeout;
            std::string buffer(64 * 1024, '\0');
            while (!answer)
            {
                if (auto event = state->decoder.next())
                {
                    if (event->type != AgentHost::DecodeEvent::Type::frame)
                    {
                        return fail_attached("malformed frame during HELLO");
                    }
                    if (event->frame.kind == FrameKind::welcome || event->frame.kind == FrameKind::refused)
                    {
                        answer = std::move(event->frame);
                    }
                    continue;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    return fail_attached("no WELCOME within 10 s");
                }
                const auto result = state->stream->read_some(buffer.data(), buffer.size(), kReadPoll);
                if (result.status == Platform::LocalPipeStream::ReadStatus::data)
                {
                    state->decoder.feed(std::string_view(buffer.data(), result.bytes));
                }
                else if (result.status != Platform::LocalPipeStream::ReadStatus::timeout)
                {
                    return fail_attached("connection closed during HELLO");
                }
            }
        }
        if (answer->kind == FrameKind::refused)
        {
            return fail_attached(std::string("refused at HELLO: ") + refuse_reason_text(answer->arg));
        }
        if (const auto welcome = AgentHost::decode_host_status(answer->payload);
            !welcome || static_cast<long long>(welcome->child_pid) != state->child_pid)
        {
            return fail_attached("malformed WELCOME");
        }
        if (!state->send(FrameKind::read, 0, {}, kFrameWriteTimeout))
        {
            return fail_attached("READ could not be sent");
        }

        auto client = std::make_shared<AgentHostClient>(std::move(state));
        State& s = *client->state_;
        s.reader = std::jthread([&s](std::stop_token stop) { s.reader_loop(stop); });

        // host_pid / host_start_time now: synchronously on a restart (the row exists), by the bounded retry on a
        // fresh launch (the route creates the row after this spawn returns).
        AgentHostRow ready_row{.host_pid = s.host_pid, .host_start_time = s.host_start, .host_pipe = s.pipe, .host_token = s.token,
            .host_acked_offset = 0};
        if (s.writer)
        {
            bool done = false;
            if (row_before)
            {
                auto written = s.writer(s.session_id, ready_row);
                done = written && *written;
            }
            if (done)
            {
                s.row_persisted.store(true);
            }
            else
            {
                s.persister = std::jthread([&s, ready_row](std::stop_token stop) { s.persist_loop(stop, ready_row); });
            }
        }
        log_line("agent-host launched session=" + s.session_id + " kind=" + (s.launch_kind == AgentHostLaunchKind::Fresh ? "fresh" : "restart")
            + " hostPid=" + std::to_string(s.host_pid) + " childPid=" + std::to_string(s.child_pid) + " pipe=" + s.pipe + " token=<redacted>");
        register_client(s.session_id, client);
        return client;
    }

    AgentHostClient::~AgentHostClient()
    {
        if (!state_)
        {
            return;
        }
        State& s = *state_;
        s.persister.request_stop();
        if (s.persister.joinable())
        {
            s.persister.join();
        }
        s.reader.request_stop();
        if (s.reader.joinable())
        {
            s.reader.join();
        }
        // Then the retry thread (it waits on the reader's stop token, already requested) and abandon's
        // canceller -- only now, with the reader gone, is nothing else able to touch `retry`.
        if (s.retry.joinable())
        {
            s.retry.join();
        }
        s.canceller.request_stop();
        if (s.canceller.joinable())
        {
            s.canceller.join();
        }
        unregister_client(s.session_id);
        if (current_overrides().abandon_on_destroy)
        {
            // Test knob: what a killed daemon leaves behind -- no final ACK, no DETACH, the pipe just breaks.
            std::lock_guard<std::mutex> lock(s.write_mutex);
            if (s.stream)
            {
                s.stream->cancel();
            }
            return;
        }
        bool gone = false;
        std::uint64_t final_ack = 0;
        {
            std::lock_guard<std::mutex> lock(s.m);
            gone = s.host_gone;
            // Once the CHILD has exited, everything handed out is final (the reap pass persisted it and no
            // adopt will ever replay it) -- ACK it so the host can delete its spool and exit. While it lives, only
            // what a persist site acked (ack_target) is ACKed: the rest must stay replayable for the next adopt.
            const std::uint64_t target = s.exited ? std::max(s.ack_target, s.delivered) : s.ack_target;
            if (target > s.ack_sent)
            {
                final_ack = target;
            }
        }
        if (!gone)
        {
            if (final_ack != 0)
            {
                (void)s.send(FrameKind::ack, final_ack, {}, kDetachWriteTimeout); // what the reader had not sent yet
            }
            // Disconnect, never kill: the host keeps the child and keeps spooling.
            const bool detach_sent = s.send(FrameKind::detach, 0, {}, kDetachWriteTimeout).has_value();
            if (detach_sent)
            {
                // A written DETACH is only in the pipe buffer. The host clears its attached client
                // when its reader thread processes it, and a next client's HELLO (its own connection, its own
                // reader) handled before that is REFUSED(2) -- so wait until the host closes this connection (it
                // does right after processing DETACH), bounded: a hung host or one that never closes costs at most
                // kAgentHostDetachCloseWait. Nothing else reads or swaps `stream` now: reader, retry, persister and
                // canceller are joined above. Whatever the host still sends (DATA) is discarded, as the cancel
                // below would have discarded it.
                Platform::LocalPipeStream* stream = nullptr;
                {
                    std::lock_guard<std::mutex> lock(s.write_mutex);
                    stream = s.stream.get();
                }
                const auto started = std::chrono::steady_clock::now();
                const auto deadline = started + kAgentHostDetachCloseWait;
                bool closed = false;
                std::array<char, 16 * 1024> drain{};
                while (stream != nullptr && std::chrono::steady_clock::now() < deadline)
                {
                    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
                    const auto result = stream->read_some(drain.data(), drain.size(), std::clamp(left, std::chrono::milliseconds(1), kReadPoll));
                    if (result.status != Platform::LocalPipeStream::ReadStatus::data
                        && result.status != Platform::LocalPipeStream::ReadStatus::timeout)
                    {
                        closed = true; // closed or error: the host is done with this connection either way
                        break;
                    }
                }
                const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
                log_line("agent-host detached session=" + s.session_id + " hostPid=" + std::to_string(s.host_pid)
                    + (closed ? " hostClosedAfterMs=" : " hostDidNotCloseWithinMs=") + std::to_string(waited.count()));
            }
            else
            {
                log_line("agent-host detached session=" + s.session_id + " hostPid=" + std::to_string(s.host_pid) + " detachSendFailed=1");
            }
        }
        std::lock_guard<std::mutex> lock(s.write_mutex);
        if (s.stream)
        {
            s.stream->cancel();
        }
    }

    std::string AgentHostClient::read_output(std::optional<std::size_t> max_bytes)
    {
        State& s = *state_;
        // The in-process read_output's adapter rule (ProcessSupervisor.cpp) -- what is
        // handed out goes through the adapter's persist filter (redaction, line framing) and is followed by the
        // transcript lines it synthesized -- applied here at read time, so the offsets/acks below stay RAW spool
        // offsets (the replay cursor) while the bytes handed out are the filtered ones.
        std::lock_guard<std::mutex> read_lock(s.read_mutex);
        std::string raw;
        bool capped = false;
        bool final = false;
        std::shared_ptr<SessionHarness> harness;
        {
            std::lock_guard<std::mutex> lock(s.m);
            capped = max_bytes.has_value() && s.output.size() > *max_bytes;
            std::size_t take = max_bytes ? std::min(*max_bytes, s.output.size()) : s.output.size();
            // While the stream is open, only whole records (see the header) -- every delivered offset is then a
            // delimiter boundary, i.e. a valid READ offset for the next adopt's replay.
            const bool ended = s.exited || s.host_gone || s.output_closed;
            if (!ended)
            {
                take = record_boundary(s.output, take, s.delimiter);
            }
            raw = s.output.substr(0, take);
            s.output.erase(0, take);
            s.delivered += take;
            if (s.auto_ack && take > 0)
            {
                s.ack_target = std::max(s.ack_target, s.delivered);
            }
            harness = s.control_harness;
            // End of stream, everything handed out: the adapter's one final flush (the in-process reader's
            // filter_persisted_output({}, true) at EOF).
            final = ended && s.output.empty() && !s.filter_flushed && harness != nullptr;
        }
        if (!harness)
        {
            return raw;
        }
        std::string out = raw.empty() ? std::string() : harness->filter_persisted_output(raw, false);
        if (final)
        {
            s.filter_flushed = true;
            out += harness->filter_persisted_output({}, true);
        }
        if (!out.empty())
        {
            s.output_mid_line = out.back() != '\n';
        }
        if (capped || s.output_mid_line)
        {
            return out; // a capped read never carries the adapter's lines; mid-line, they wait for the boundary
        }
        out += harness->take_transcript_output();
        return out;
    }

    std::string AgentHostClient::read_error()
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        return std::exchange(s.error_output, std::string());
    }

    bool AgentHostClient::output_closed()
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        return s.output_closed || s.exited || s.host_gone;
    }

    std::expected<void, Error> AgentHostClient::write_input(
        const std::string& text, std::optional<std::chrono::steady_clock::time_point> deadline)
    {
        State& s = *state_;
        const auto expired = [&] {
            // The ProcessInputWriter rule: expiry closes stdin permanently -- a partial frame is never followed.
            {
                std::lock_guard<std::mutex> lock(s.m);
                s.input_closed = true;
            }
            (void)s.send(FrameKind::close_input, 0, {}, std::chrono::milliseconds(2000));
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: deadline expired; stdin closed, delivery uncertain"});
        };
        std::unique_lock<std::timed_mutex> input_lock(s.input_mutex, std::defer_lock);
        if (deadline)
        {
            if (!input_lock.try_lock_until(*deadline))
            {
                return expired();
            }
        }
        else
        {
            input_lock.lock();
        }
        {
            std::lock_guard<std::mutex> lock(s.m);
            if (s.exited || s.host_gone)
            {
                return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: process has already exited"});
            }
            if (s.input_closed)
            {
                return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: stdin is closed"});
            }
        }
        // INPUT frames are capped at kMaxFramePayload: a larger text goes as consecutive frames under the input
        // lock, each one acknowledged before the next; a failure after the first leaves a partial frame behind,
        // so stdin is then closed for good (same rule as a deadline).
        std::size_t offset = 0;
        bool any_sent = false;
        do
        {
            const std::size_t chunk = std::min(text.size() - offset, AgentHost::kMaxFramePayload);
            const auto write_timeout = deadline ? std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now())
                                                : kFrameWriteTimeout;
            if (write_timeout.count() <= 0)
            {
                input_lock.unlock();
                return expired();
            }
            std::uint64_t id = 0;
            {
                // The abandon check and the in-flight count under one lock, so abandon_input() either sees
                // this send coming (and cancels the stream under it) or this send sees the abandon and never starts.
                std::lock_guard<std::mutex> lock(s.m);
                if (s.input_abandoned)
                {
                    return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: input abandoned (daemon teardown); delivery uncertain"});
                }
                id = s.next_request_id++;
                s.input_replies[id] = std::nullopt;
                ++s.input_sends_in_flight;
            }
            const bool sent = s.send(FrameKind::input, id, std::string_view(text).substr(offset, chunk), write_timeout).has_value();
            {
                std::lock_guard<std::mutex> lock(s.m);
                --s.input_sends_in_flight;
            }
            s.cv.notify_all();      // wait_input_writers_gone() waits for the in-flight count to drop
            s.wake_cv.notify_all(); // ... and so does abandon_input()'s canceller
            if (!sent)
            {
                std::lock_guard<std::mutex> lock(s.m);
                s.input_replies.erase(id);
                s.input_closed = s.input_closed || any_sent;
                if (s.input_abandoned)
                {
                    // abandon_input() cancelled the stream under this write (a partial frame may be in the
                    // pipe; the host discards it with the connection -- the child's stdin never sees it).
                    return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: input abandoned (daemon teardown); delivery uncertain"});
                }
                return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: agent host connection failed"});
            }
            std::unique_lock<std::mutex> lock(s.m);
            const auto ready = [&] { return s.input_replies[id].has_value() || s.host_gone || s.input_abandoned; };
            if (deadline)
            {
                if (!s.cv.wait_until(lock, *deadline, ready))
                {
                    s.input_replies.erase(id);
                    lock.unlock();
                    input_lock.unlock();
                    return expired();
                }
            }
            else
            {
                s.cv.wait(lock, ready);
            }
            auto reply = std::move(s.input_replies[id]);
            s.input_replies.erase(id);
            if (!reply && s.input_abandoned && !s.host_gone)
            {
                // abandon_input() (daemon teardown) -- the host may still deliver it; the child keeps its stdin.
                return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: input abandoned (daemon teardown); delivery uncertain"});
            }
            if (!reply)
            {
                return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: process has already exited"});
            }
            if (!*reply)
            {
                const std::string& reason = reply->error();
                if (any_sent || reason == "deadline" || reason == "stdin closed")
                {
                    s.input_closed = true;
                }
                if (reason == "deadline")
                {
                    return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: deadline expired; stdin closed, delivery uncertain"});
                }
                if (reason == "child exited")
                {
                    return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: process has already exited"});
                }
                if (reason == "connection lost")
                {
                    // fail_pending_locked() -- the connection ended before the host answered.
                    return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: agent host connection lost; delivery uncertain"});
                }
                return std::unexpected(Error{.code = 0, .message = "AgentProcess::write_input: agent host: " + reason});
            }
            any_sent = true;
            offset += chunk;
        } while (offset < text.size());
        return {};
    }

    std::expected<void, Error> AgentHostClient::close_input()
    {
        State& s = *state_;
        std::lock_guard<std::mutex> control(s.control_mutex);
        {
            std::lock_guard<std::mutex> lock(s.m);
            if (s.host_gone || s.exited)
            {
                s.input_closed = true;
                return {};
            }
            s.input_closed = true;
            s.close_waiting = true;
            s.close_reply.reset();
        }
        if (!s.send(FrameKind::close_input, 0, {}, kFrameWriteTimeout))
        {
            std::lock_guard<std::mutex> lock(s.m);
            s.close_waiting = false;
            return {}; // the host is going away: its stdin goes with it
        }
        std::unique_lock<std::mutex> lock(s.m);
        const bool answered = s.cv.wait_for(lock, kCloseInputWait, [&] { return s.close_reply.has_value() || s.host_gone || s.exited; });
        s.close_waiting = false;
        if (answered && s.close_reply && !*s.close_reply)
        {
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::close_input: agent host: " + s.close_reply->error()});
        }
        return {};
    }

    ProcessStatus AgentHostClient::status()
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        return s.exited || s.host_gone ? ProcessStatus::Exited : ProcessStatus::Running;
    }

    bool AgentHostClient::has_root_exited()
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        return s.exited || s.host_gone;
    }

    void AgentHostClient::kill()
    {
        State& s = *state_;
        {
            std::lock_guard<std::mutex> lock(s.m);
            if (s.exited || s.host_gone)
            {
                return;
            }
            s.kill_requested = true; // A re-attach in flight (or about to start) re-sends it
        }
        log_line("agent-host kill session=" + s.session_id + " hostPid=" + std::to_string(s.host_pid));
        if (!s.send(FrameKind::kill, 0, {}, kFrameWriteTimeout))
        {
            std::lock_guard<std::mutex> lock(s.m);
            if (!s.reattaching_now)
            {
                return;
            }
            // No connection right now, a re-attach is running -- fall through to the same bounded wait.
        }
        std::unique_lock<std::mutex> lock(s.m);
        (void)s.cv.wait_for(lock, kKillWait, [&] { return s.exited || s.host_gone; });
    }

    std::expected<InterruptOutcome, Error> AgentHostClient::interrupt(InterruptFallback fallback)
    {
        // The in-process AgentProcess::interrupt's shape (ProcessSupervisor.cpp),
        // its outcomes, bound and error texts, with the console helper moved to the host. See the file comment.
        State& s = *state_;
        std::lock_guard<std::mutex> control(s.control_mutex);
        {
            std::lock_guard<std::mutex> lock(s.m);
            if (s.exited || s.host_gone)
            {
                return InterruptOutcome{.mechanism = InterruptMechanism::AlreadyExited}; // no frame
            }
        }
        const std::string who = "session=" + s.session_id + " childPid=" + std::to_string(s.child_pid);

        // Snapshot -- an adopted client gets its adapter after the reader started.
        if (const std::shared_ptr<SessionHarness> harness = s.adapter())
        {
            // The daemon owns the frame, the id and the reply correlation: the adapter encodes, INPUT carries it
            // to the child's stdin, the reader thread's observe_control_output() resolves the acknowledgement.
            auto request = harness->begin_interrupt();
            if (!request)
            {
                log_line("agent-host interrupt-control-request " + who + " outcome=adapter_refused");
                return std::unexpected(request.error()); // never the console helper: the adapter refused to encode one
            }
            const auto sent = write_input(request->wire, std::chrono::steady_clock::now() + std::chrono::milliseconds(kControlResponseWaitMs));
            const InterruptAcknowledgement acknowledgement = sent
                ? await_interrupt_acknowledgement(*request, std::chrono::milliseconds(kControlResponseWaitMs))
                : InterruptAcknowledgement::Unknown;
            // Every path abandons: a no-op once answered, and it keeps the adapter's pending map bounded.
            harness->abandon_interrupt(request->id);
            if (sent)
            {
                if (auto mapped = interrupt_outcome_for(acknowledgement))
                {
                    log_line("agent-host interrupt-control-request " + who + " outcome=" + (mapped->has_value() ? "success" : "error_response"));
                    return std::move(*mapped);
                }
                log_line("agent-host interrupt-control-request " + who + " outcome=timeout_fallback_to_console_helper");
            }
            else
            {
                log_line("agent-host interrupt-control-request " + who + " outcome=write_failed_fallback_to_console_helper message="
                    + sent.error().message);
            }
            if (fallback == InterruptFallback::None)
            {
                // A lead interrupt is harness-level only: no INTERRUPT frame, no console dance.
                return std::unexpected(Error{
                    .code = 0,
                    .message = "AgentProcess::interrupt: the harness did not acknowledge the control_request within "
                        + std::to_string(kControlResponseWaitMs) + "ms (console-helper fallback disabled for this caller)"});
            }
        }
        else if (fallback == InterruptFallback::None)
        {
            log_line("agent-host interrupt " + who + " outcome=refused_no_control_request_support (no INTERRUPT frame)");
            return std::unexpected(Error{
                .code = 0,
                .message = "AgentProcess::interrupt: this harness was not spawned with stream-json control_request support "
                           "(console-helper fallback disabled for this caller)"});
        }

        // The console fallback, host-side: INTERRUPT(fallback=0) -> the host runs kaarne-interrupt-helper against its
        // child (bounded there) -> INTERRUPT_RESULT.
        {
            std::lock_guard<std::mutex> lock(s.m);
            if (s.exited || s.host_gone)
            {
                return InterruptOutcome{.mechanism = InterruptMechanism::AlreadyExited};
            }
            s.interrupt_waiting = true;
            s.interrupt_reply.reset();
        }
        if (!s.send(FrameKind::interrupt, 0, {}, kFrameWriteTimeout))
        {
            std::lock_guard<std::mutex> lock(s.m);
            s.interrupt_waiting = false;
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::interrupt: agent host connection failed"});
        }
        std::unique_lock<std::mutex> lock(s.m);
        const bool answered = s.cv.wait_for(lock, kControlReplyTimeout, [&] { return s.interrupt_reply.has_value() || s.host_gone; });
        s.interrupt_waiting = false;
        if (!answered || !s.interrupt_reply)
        {
            if (s.exited || s.host_gone)
            {
                return InterruptOutcome{.mechanism = InterruptMechanism::AlreadyExited};
            }
            return std::unexpected(Error{.code = 0, .message = "AgentProcess::interrupt: agent host did not answer"});
        }
        switch (static_cast<AgentHost::InterruptResultCode>(s.interrupt_reply->first))
        {
        case AgentHost::InterruptResultCode::control_request_acked: return InterruptOutcome{.mechanism = InterruptMechanism::ControlRequest};
        case AgentHost::InterruptResultCode::console_helper: return InterruptOutcome{.mechanism = InterruptMechanism::ConsoleHelper};
        case AgentHost::InterruptResultCode::already_exited: return InterruptOutcome{.mechanism = InterruptMechanism::AlreadyExited};
        case AgentHost::InterruptResultCode::failed: break;
        }
        return std::unexpected(Error{.code = 0, .message = "AgentProcess::interrupt: agent host: " + interrupt_failure_text(s.interrupt_reply->second)});
    }

    std::optional<int> AgentHostClient::wait(std::optional<int> timeout_ms)
    {
        State& s = *state_;
        std::unique_lock<std::mutex> lock(s.m);
        const auto done = [&] { return s.exited || s.host_gone; };
        if (timeout_ms)
        {
            if (!s.cv.wait_for(lock, std::chrono::milliseconds(*timeout_ms), done))
            {
                return std::nullopt;
            }
        }
        else
        {
            s.cv.wait(lock, done);
        }
        return s.exit_code;
    }

    std::optional<std::uint64_t> AgentHostClient::delivered_offset()
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        return s.delivered;
    }

    void AgentHostClient::ack(std::uint64_t offset)
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        s.auto_ack = false; // a persist site acks from now on -- never again on read alone
        s.ack_target = std::max(s.ack_target, std::min(offset, s.delivered));
    }

    long long AgentHostClient::child_pid() const { return state_->child_pid; }
    unsigned long long AgentHostClient::child_start_token() const { return state_->child_start; }
    long long AgentHostClient::host_pid() const { return state_->host_pid; }
    unsigned long long AgentHostClient::host_start_token() const { return state_->host_start; }
    const std::string& AgentHostClient::pipe() const { return state_->pipe; }
    bool AgentHostClient::row_persisted() const { return state_->row_persisted.load(); }

    std::vector<AgentHost::ProcEntry> AgentHostClient::cached_procs() const
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        return s.procs_cache;
    }

    void AgentHostClient::set_auto_ack(bool enabled)
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        s.auto_ack = enabled;
    }

    AgentHostLoss AgentHostClient::connection_loss() const
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        return s.host_gone ? s.loss : AgentHostLoss::None;
    }

    bool AgentHostClient::take_loss_report()
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        return !std::exchange(s.loss_reported, true);
    }

    void AgentHostClient::abandon_input()
    {
        State& s = *state_;
        bool start_canceller = false;
        {
            std::lock_guard<std::mutex> lock(s.m);
            s.input_abandoned = true;
            s.input_closed = true; // this client never writes again; nothing is sent to the host
            if (s.input_sends_in_flight > 0 && !s.canceller_started)
            {
                s.canceller_started = true;
                start_canceller = true;
                s.abandon_cancel_misses = current_overrides().abandon_cancel_misses;
            }
        }
        s.cv.notify_all();
        s.wake_cv.notify_all(); // A re-attach in its backoff ends now
        if (!start_canceller)
        {
            return;
        }
        // A writer is inside send() -- possibly blocked in the pipe write itself (the host stopped reading)
        // for up to its 10 s bound, which a cv notify cannot reach. Cancel the stream under it (stream_mutex only:
        // that writer holds write_mutex) and repeat until it has left, bounded: a cancel that lands between the
        // stream's cancelled-flag check and its WriteFile/poll misses that one call, the next one catches it.
        // The repeats run on this client's canceller thread, never on the caller's (which
        // may hold AgentSessionRegistry::mutex_: erase() -> SessionDelivery::stop()).
        log_line("agent-host abandon-input session=" + s.session_id + " hostPid=" + std::to_string(s.host_pid)
            + " -- cancelling the connection under a blocked INPUT write (the host keeps the child)");
        s.abandon_cancel();
        s.canceller = std::jthread([&s](std::stop_token stop) { s.cancel_until_writers_left(stop); });
    }

    bool AgentHostClient::wait_input_writers_gone(std::chrono::milliseconds bound)
    {
        State& s = *state_;
        std::unique_lock<std::mutex> lock(s.m);
        return s.cv.wait_for(lock, bound, [&] { return s.input_sends_in_flight == 0; });
    }

    std::string AgentHostClient::host_state() const
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        if (s.reattaching_now)
        {
            return "reattaching";
        }
        if (s.host_gone && !s.exited)
        {
            switch (s.loss)
            {
            case AgentHostLoss::HostAlive: return "host-unreachable";
            case AgentHostLoss::HostDead: return "host-dead";
            case AgentHostLoss::None: break;
            }
        }
        if (s.exited || s.host_gone)
        {
            return "ended";
        }
        return "attached";
    }

    std::optional<std::string> agent_host_session_state(const std::string& session_id)
    {
        const auto client = find_agent_host_client(session_id);
        if (client == nullptr)
        {
            return std::nullopt;
        }
        return client->host_state();
    }

    std::uint64_t AgentHostClient::reattach_count() const
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        return s.reattaches;
    }

    bool AgentHostClient::reattaching() const
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.m);
        return s.reattaching_now;
    }

    bool agent_host_session_awaiting_host(const std::string& session_id)
    {
        const auto client = find_agent_host_client(session_id);
        return client != nullptr && (client->connection_loss() == AgentHostLoss::HostAlive || client->reattaching());
    }

    void AgentHostClient::drop_connection_for_test()
    {
        State& s = *state_;
        std::lock_guard<std::mutex> lock(s.write_mutex);
        if (s.stream)
        {
            s.stream->cancel(); // the reader sees `closed` and classifies the loss like any other
        }
    }

    std::string agent_host_lost_note(long long host_pid, long long child_pid)
    {
        return "agent host died while the daemon was attached (host pid " + std::to_string(host_pid) + ", child pid "
            + std::to_string(child_pid) + "): the connection ended without an exit report, so the harness exit code is unknown";
    }

    std::vector<AgentHost::ProcEntry> AgentHostClient::procs(std::chrono::milliseconds timeout)
    {
        State& s = *state_;
        std::unique_lock<std::mutex> control(s.control_mutex, std::defer_lock);
        if (!control.try_lock())
        {
            return {}; // another round trip (interrupt/close/procs) is in flight; the next tick asks again
        }
        {
            std::lock_guard<std::mutex> lock(s.m);
            if (s.host_gone)
            {
                return {};
            }
            s.procs_waiting = true;
            s.procs_reply.reset();
        }
        if (!s.send(FrameKind::procs, 0, {}, timeout))
        {
            std::lock_guard<std::mutex> lock(s.m);
            s.procs_waiting = false;
            return {};
        }
        std::unique_lock<std::mutex> lock(s.m);
        (void)s.cv.wait_for(lock, timeout, [&] { return s.procs_reply.has_value() || s.host_gone; });
        s.procs_waiting = false;
        if (!s.procs_reply)
        {
            return {};
        }
        return std::move(*s.procs_reply);
    }

    // ---- Adopt, lookup, dead-host spool ----------------------------------------------------------------------

    std::string_view agent_host_hello_name(AgentHostHello hello)
    {
        switch (hello)
        {
        case AgentHostHello::Welcome: return "welcome";
        case AgentHostHello::RefusedToken: return "refused-token";
        case AgentHostHello::RefusedAttached: return "refused-attached";
        case AgentHostHello::RefusedOther: return "refused-other";
        case AgentHostHello::Unreachable: return "unreachable";
        }
        return "unknown";
    }

    std::shared_ptr<AgentHostClient> find_agent_host_client(const std::string& session_id)
    {
        std::lock_guard<std::mutex> lock(g_clients_mutex);
        const auto it = g_clients.find(session_id);
        return it == g_clients.end() ? nullptr : it->second.lock();
    }

    std::filesystem::path agent_host_spool_dir() { return kaarne_home_dir() / "agent-spool"; }

    namespace
    {
        // `<sessionId>.<16 hex>.<ext>` -> the base offset; nullopt for any other name.
        [[nodiscard]] std::optional<std::uint64_t> segment_base(const std::string& file_name, const std::string& session_id, std::string_view ext)
        {
            const std::string prefix = session_id + ".";
            const std::string suffix = "." + std::string(ext);
            if (file_name.size() != prefix.size() + 16 + suffix.size() || !file_name.starts_with(prefix) || !file_name.ends_with(suffix))
            {
                return std::nullopt;
            }
            const std::string hex = file_name.substr(prefix.size(), 16);
            std::uint64_t value = 0;
            for (const char c : hex)
            {
                value <<= 4;
                if (c >= '0' && c <= '9')
                {
                    value |= static_cast<std::uint64_t>(c - '0');
                }
                else if (c >= 'a' && c <= 'f')
                {
                    value |= static_cast<std::uint64_t>(c - 'a' + 10);
                }
                else if (c >= 'A' && c <= 'F')
                {
                    value |= static_cast<std::uint64_t>(c - 'A' + 10);
                }
                else
                {
                    return std::nullopt;
                }
            }
            return value;
        }
    } // namespace

    std::expected<AgentHostSpoolTail, std::string> read_agent_host_spool_tail(
        const std::filesystem::path& spool_dir, const std::string& session_id, std::uint64_t from)
    {
        AgentHostSpoolTail tail;
        tail.start = from;
        tail.end = from;
        if (session_id.empty())
        {
            return std::unexpected(std::string("empty session id"));
        }
        std::vector<std::pair<std::uint64_t, std::filesystem::path>> segments;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(spool_dir, ec), end; !ec && it != end; it.increment(ec))
        {
            if (const auto base = segment_base(it->path().filename().string(), session_id, "out"))
            {
                segments.emplace_back(*base, it->path());
            }
        }
        if (ec && ec != std::errc::no_such_file_or_directory)
        {
            return std::unexpected("cannot list " + spool_dir.string() + ": " + ec.message());
        }
        std::sort(segments.begin(), segments.end());
        tail.segments = segments.size();
        bool first = true;
        for (const auto& [base, path] : segments)
        {
            std::error_code size_ec;
            const std::uint64_t size = std::filesystem::file_size(path, size_ec);
            if (size_ec)
            {
                return std::unexpected("cannot size " + path.string() + ": " + size_ec.message());
            }
            const std::uint64_t seg_end = base + size;
            if (seg_end <= from)
            {
                continue;
            }
            std::uint64_t read_from = std::max(base, from);
            if (first)
            {
                first = false;
                if (base > from)
                {
                    tail.gap = base - from; // the host truncated past the row's cursor
                }
                tail.start = read_from;
            }
            else if (base != tail.start + tail.bytes.size())
            {
                return std::unexpected("segments are not contiguous at " + path.filename().string());
            }
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::unexpected("cannot open " + path.string());
            }
            in.seekg(static_cast<std::streamoff>(read_from - base));
            std::string chunk(static_cast<std::size_t>(seg_end - read_from), '\0');
            in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            chunk.resize(static_cast<std::size_t>(in.gcount()));
            tail.bytes += chunk;
        }
        tail.end = tail.start + tail.bytes.size();
        return tail;
    }

    std::size_t remove_agent_host_spool(const std::filesystem::path& spool_dir, const std::string& session_id, std::vector<std::string>* failed)
    {
        std::size_t removed = 0;
        if (session_id.empty())
        {
            return 0;
        }
        std::vector<std::filesystem::path> victims;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(spool_dir, ec), end; !ec && it != end; it.increment(ec))
        {
            const std::string name = it->path().filename().string();
            if (segment_base(name, session_id, "out") || segment_base(name, session_id, "err") || name == session_id + ".idx"
                || name == session_id + ".err.idx")
            {
                victims.push_back(it->path());
            }
        }
        // A host that died a moment ago can still hold a segment open for a few ms (handle teardown, or a scanner
        // opening the freshly closed file): a sharing violation is retried, bounded (20 x 100 ms).
        constexpr int kRemoveTries = 20;
        constexpr auto kRemoveSpacing = std::chrono::milliseconds(100);
        for (const auto& path : victims)
        {
            std::error_code remove_ec;
            bool gone = false;
            for (int attempt = 0; attempt < kRemoveTries && !gone; ++attempt)
            {
                if (attempt > 0)
                {
                    std::this_thread::sleep_for(kRemoveSpacing);
                }
                remove_ec.clear();
                gone = std::filesystem::remove(path, remove_ec) || !remove_ec; // false + no error = already gone
            }
            if (gone)
            {
                ++removed;
            }
            else if (failed != nullptr)
            {
                failed->push_back(path.filename().string() + (remove_ec ? ": " + remove_ec.message() : std::string()));
            }
        }
        return removed;
    }

    AgentHostClient::AttachResult AgentHostClient::attach(const AttachRequest& request)
    {
        AttachResult result;
        const AgentHostTestOverrides overrides = current_overrides();
        const std::string who = "session=" + request.session_id;

        // Connect (3 tries, 500 ms apart).
        std::unique_ptr<Platform::LocalPipeStream> stream;
        std::string connect_error;
        for (int attempt = 0; attempt < kAttachConnectTries && !stream; ++attempt)
        {
            if (attempt > 0)
            {
                std::this_thread::sleep_for(kAttachConnectSpacing);
            }
            auto connected = Platform::connect_local_pipe(request.pipe, kAttachConnectSpacing);
            if (connected)
            {
                stream = std::move(*connected);
            }
            else
            {
                connect_error = connected.error().message;
            }
        }
        if (!stream)
        {
            result.hello = AgentHostHello::Unreachable;
            result.message = "connect failed after " + std::to_string(kAttachConnectTries) + " tries: " + connect_error;
            log_line("agent-host adopt unreachable " + who + " pipe=" + request.pipe + " message=" + connect_error);
            return result;
        }

        auto state = std::make_unique<State>();
        state->session_id = request.session_id;
        state->pipe = request.pipe;
        state->launch_kind = AgentHostLaunchKind::Adopt;
        state->stream = std::move(stream);
        State& s0 = *state;
        const auto drop = [&](AgentHostHello hello, const std::string& message) {
            result.hello = hello;
            result.client.reset();
            result.message = message;
            std::lock_guard<std::mutex> lock(s0.write_mutex);
            if (s0.stream)
            {
                s0.stream->cancel(); // just close: the host keeps the child (never DETACH-less KILL, never a kill)
            }
            return result;
        };
        // The handshake the in-process re-attach shares (State::handshake). The client's offsets
        // start at the row's cursor: delivered_offset() is absolute.
        State::HandshakeRequest handshake_request;
        handshake_request.label = "adopt";
        handshake_request.hello_token = request.token;
        handshake_request.read_offset = request.acked_offset;
        handshake_request.crash_after_rotate = overrides.crash_after_rotate;
        handshake_request.persist_token = request.persist_token;
        handshake_request.prepare_read = [&s0](std::uint64_t offset) {
            s0.next_data_offset = offset;
            s0.delivered = offset;
            s0.ack_target = offset;
            s0.ack_sent = offset;
            s0.observed_end = offset;
            s0.auto_ack = false; // acks follow the persist from the first byte
        };
        handshake_request.reply_timeout = kAttachReplyTimeout;
        handshake_request.first_replay_timeout = kAttachFirstReplayTimeout;
        const State::HandshakeResult shaken = s0.handshake(*s0.stream, handshake_request);
        result.attached_pid = shaken.attached_pid;
        if (shaken.hello != AgentHostHello::Welcome)
        {
            return drop(shaken.hello, shaken.message);
        }
        result.welcome = shaken.welcome;
        result.spool_end = shaken.spool_end;
        result.token_persisted = shaken.token_persisted;
        const std::uint64_t read_offset = shaken.read_offset;
        result.read_offset = read_offset;

        auto client = std::make_shared<AgentHostClient>(std::move(state));
        State& s = *client->state_;
        s.reader = std::jthread([&s](std::stop_token stop) { s.reader_loop(stop); });
        register_client(s.session_id, client);
        log_line("agent-host attached session=" + s.session_id + " hostPid=" + std::to_string(s.host_pid) + " childPid="
            + std::to_string(s.child_pid) + " readOffset=" + std::to_string(read_offset) + " spoolEnd=" + std::to_string(result.spool_end)
            + " exited=" + (result.welcome.exited ? "1" : "0") + " tokenPersisted=" + (result.token_persisted ? "1" : "0") + " token=<redacted>");
        result.hello = AgentHostHello::Welcome;
        result.client = std::move(client);
        return result;
    }

    // ---- renamed-away host images ---------------------------------------

    bool is_stale_agent_host_image_name(std::string_view file_name)
    {
        // The deploy script's rename: <image>.old-<yyyymmddHHMMSS>; any run of ASCII digits is accepted, nothing else.
        const bool windows = !exe_suffix().empty(); // NTFS names are case-insensitive; POSIX names are not
        const auto matches = [&](const std::string& prefix) {
            if (file_name.size() <= prefix.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < prefix.size(); ++i)
            {
                const char a = file_name[i];
                const char b = prefix[i];
                const bool same = windows ? std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)) : a == b;
                if (!same)
                {
                    return false;
                }
            }
            return std::all_of(file_name.begin() + static_cast<std::ptrdiff_t>(prefix.size()), file_name.end(),
                [](char c) { return c >= '0' && c <= '9'; });
        };
        return matches(std::string(Brand::kAgentHostBinaryName) + exe_suffix() + ".old-");
    }

    AgentHostImageSweep sweep_stale_agent_host_images(const std::filesystem::path& install_dir, std::size_t cap)
    {
        AgentHostImageSweep sweep;
        if (install_dir.empty())
        {
            return sweep;
        }
        // Names first (one directory listing, nothing deleted while iterating), sorted so the oldest stamp goes first.
        std::vector<std::filesystem::path> matches;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(install_dir, ec), end; !ec && it != end; it.increment(ec))
        {
            const std::filesystem::path& path = it->path();
            if (!is_stale_agent_host_image_name(path.filename().string()))
            {
                continue;
            }
            std::error_code status_ec;
            const auto status = std::filesystem::symlink_status(path, status_ec);
            if (status_ec || !std::filesystem::is_regular_file(status))
            {
                continue; // a directory, a link or anything else with that name is never touched
            }
            matches.push_back(path);
        }
        std::sort(matches.begin(), matches.end());
        for (const auto& path : matches)
        {
            if (sweep.removed.size() + sweep.skipped.size() >= cap)
            {
                sweep.capped = true;
                break;
            }
            std::error_code remove_ec;
            if (std::filesystem::remove(path, remove_ec) && !remove_ec)
            {
                sweep.removed.push_back(path.filename().string());
            }
            else
            {
                sweep.skipped.push_back(path.filename().string()); // locked: a running host's image (Windows)
            }
        }
        return sweep;
    }
} // namespace kaarne::Orchestrator
