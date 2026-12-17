// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Embedding/Provider.hpp"
#include "kaarne/Indexing/RemoteIngestJob.hpp"
#include "kaarne/Mcp/CallContext.hpp"
#include "kaarne/Mcp/Error.hpp"
#include "kaarne/Mcp/FreezeTrap.hpp"
#include "kaarne/Mcp/JsonRpc.hpp"
#include "kaarne/Mcp/RouteTable.hpp" // RouteRecorder, the register_*_routes parameter
#include "kaarne/Mcp/Tools/ContextRotation.hpp" // TranscriptDrainTickReport::context_rotation
#include "kaarne/Mcp/Tools/ApiErrorResume.hpp"  // TranscriptDrainTickReport::api_resume
#include "kaarne/Mcp/Tools/RepoTarget.hpp"
#include "kaarne/Orchestrator/AgentSessionRegistry.hpp"
#include "kaarne/Orchestrator/FreeSpaceFloor.hpp" // BuildCensusState::floor_monitor
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Sessions/IngestSessionRegistry.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/DriverRegistry.hpp"
#include "kaarne/Storage/JobStore.hpp" // JobRunner
#include "kaarne/Storage/LockTrace.hpp"
#include "kaarne/Storage/PeriodicBackup.hpp"
#include "kaarne/Storage/ReapRunStore.hpp" // ReapRunSink / run_recorded_reap_wake
#include "kaarne/Storage/SnapshotReader.hpp" // work-board reads off the writer
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Storage/WriteQueue.hpp"
#include "kaarne/Tasks/TaskRegistry.hpp"

// ToolDeps.hpp itself forward-declares Threadix::Threadpool (same
// reasoning as this file's own guarded forward declaration below) — no
// new hazard from including it here.
#include "kaarne/Mcp/ToolDeps.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef KAARNE_ENABLE_THREADING
// Forward-declared only — never defined in any TU that doesn't explicitly
// include the real header (Server.cpp does, guarded). A pointer/unique_ptr
// member of an incomplete type is fine in a header; only code that
// dereferences it (or an implicitly-generated special member function that
// would need to, like a default destructor) needs the complete type. That's
// exactly why Server's destructor below is declared here but DEFINED
// out-of-line in Server.cpp, instead of left implicit.
namespace Threadix
{
    class Threadpool;
} // namespace Threadix
#endif

// Same forward-declaration discipline as Threadix above, and the
// include-policy extension (.cpp files may use httplib, no
// new header may INCLUDE it): register_api_routes/authenticate_api_bearer
// below are declared against incomplete httplib types so that <httplib.h>
// itself still appears in exactly the TUs that define route handlers
// (HttpServer.cpp, ApiRoutes.cpp, Embedding/HttpProvider.cpp) and nowhere
// else. `struct` (not `class`) for Request/Response matches the vendored
// header's own declarations — MSVC warns (C4099) on a mismatch.
namespace httplib
{
    struct Request;
    struct Response;
    class Server;
} // namespace httplib

namespace kaarne::Orchestrator
{
    struct BackupSettingsResolution; // RootsConfig.hpp -- resolve_server_backup_settings below
} // namespace kaarne::Orchestrator

namespace kaarne::Mcp
{
    class CommitWatchdog; // CommitWatchdog.hpp -- ticked by Server::run_hang_watchdog

    // Kaarne's own advertised MCP revision — the one 2025-06-18 conformance
    // target. Used to
    // be duplicated as a bare literal in Server::handle_initialize AND as
    // HttpServer.cpp's own local `kProtocolVersion` constant; one shared
    // constant now, since both files already include this header.
    inline constexpr std::string_view kProtocolVersion = "2025-06-18";

    // The phone channel's in-memory state --
    // the one active pairing code (never persisted, never logged) and the
    // per-device last-use throttle. Defined in DeviceRoutes.cpp; a Server
    // owns one through a shared_ptr so this header needs only the name.
    struct DeviceChannelState;
    [[nodiscard]] std::shared_ptr<DeviceChannelState> make_device_channel_state();

    // CodexMemoryContext.hpp.
    class MemoryContextService;

    // ApiRoutes.cpp's log_http_denied (the ONE funnel every /api
    // 401/403 writes through -- its per-key throttle and the /api/status
    // `denied` counters), reachable from DeviceRoutes.cpp. Same arguments:
    // `server_instance` is the calling Server's &db().
    //
    // `route_label` non-empty replaces
    // req.path in the funnel's per-key throttle key AND in the logged
    // `route=` (and folds an unusual method to OTHER) -- for refusals an
    // UNAUTHENTICATED network peer can trigger with any path it likes (the
    // lan-scope refusal), so a scan of N distinct paths is one key, not N.
    void log_api_denied(const void* server_instance, const httplib::Request& req, std::string_view reason, std::string_view who,
        std::string_view route_label = {});

    // The number of distinct throttle keys log_http_denied holds for this
    // Server (`server_instance` = its &db()). Hard-capped at
    // kHttpDeniedMaxKeys plus one overflow key per reason: past the cap a
    // NEW key is folded into "<overflow>" instead of growing the map. Read
    // by a test (Server::http_denied_keys_for_test); ApiRoutes.cpp.
    inline constexpr std::size_t kHttpDeniedMaxKeys = 1024;
    [[nodiscard]] std::size_t http_denied_key_count(const void* server_instance);

    // What the local network may reach on the one listener.
    //   Full   (KAARNE_LAN_SCOPE unset, empty or "full"): today's behaviour.
    //   Mobile ("mobile"): a NON-loopback peer is served only static files,
    //          /healthz, /api/version, POST /api/devices/pair and the
    //          phone allowlist (DeviceRoutes.hpp's one table) with a device
    //          token; everything else 403 lan_scope before any handler.
    // Loopback peers are never narrowed. Any other value refuses to start.
    enum class LanScope : std::uint8_t
    {
        Full,
        Mobile,
    };
    inline constexpr std::string_view kLanScopeValidValues = "full, mobile";

    // KAARNE_LAN_SCOPE's value (nullopt = unset) -> the scope, or the
    // startup error text naming the valid values. Pure. DeviceRoutes.cpp.
    [[nodiscard]] std::expected<LanScope, std::string> parse_lan_scope(const std::optional<std::string>& raw);

    // The credential a request carried, as far as the LAN rule cares:
    // none (or not yet known), a principal's token, or a paired device's.
    enum class LanCredential : std::uint8_t
    {
        None,
        Principal,
        Device,
    };

    // The scope-`mobile` decision as a pure function of (peer is loopback,
    // method, decoded path without query, credential) -- the table test's
    // subject (tests/lan_scope_test.cpp). A loopback peer: always true.
    // Otherwise true only for: GET/HEAD /healthz and /api/version; POST
    // /api/devices/pair (any credential -- the code is the credential);
    // an /api route on match_device_route's allowlist WITH a device token;
    // GET/HEAD of any path outside /api, /mcp, /v1 and /internal (static
    // files, GET /m). POST /api/devices/pairings is never allowed here: it
    // is not on the allowlist. DeviceRoutes.cpp.
    [[nodiscard]] bool lan_request_allowed(bool peer_is_loopback, std::string_view method, std::string_view path, LanCredential credential);

    // The FIXED route-class label a
    // lan-scope refusal is logged and throttled under -- never the
    // peer-chosen path. One of "class:api", "class:mcp", "class:ingest"
    // (/v1), "class:internal", "class:static" (everything else), by the
    // same case-folded first segment lan_request_allowed reads. Pure.
    // DeviceRoutes.cpp.
    [[nodiscard]] std::string_view lan_route_class(std::string_view path);

    // Timed lockouts: the
    // in-memory counters behind the phone channel's limits. Pure apart
    // from its own mutex: every call takes `now`, so a test drives it with
    // an injected clock. Nothing here is persisted; a daemon restart
    // forgets every count and lockout (deliberate -- memory only).
    inline constexpr int kPairingFailuresPerAddress = 5;
    inline constexpr std::chrono::seconds kPairingFailureWindow{10 * 60};
    inline constexpr std::chrono::seconds kPairingLockout{15 * 60};
    inline constexpr std::int64_t kPairingFailuresPerCode = 20;
    inline constexpr int kBadTokensPerAddress = 10;
    inline constexpr std::chrono::seconds kBadTokenWindow{5 * 60};
    inline constexpr std::chrono::seconds kBadTokenLockout{15 * 60};
    inline constexpr int kDeviceRequestsPerWindow = 120;
    inline constexpr std::chrono::seconds kDeviceRequestWindow{60};
    // The HARD cap on each per-address
    // table (pairing, tokens). The address is peer-chosen (trivially so on
    // IPv6), so the table may never grow past this. When a NEW address
    // arrives at the cap: first the entries with neither a running lockout
    // nor a failure inside their window are dropped (the sweep); then, if
    // still full, the unlocked entries whose last failure is oldest, down
    // to 7/8 of the cap (so the next inserts are O(1) again). An entry
    // under a running lockout is NEVER evicted -- a flood must not release
    // a hostile address's lockout. If every slot holds a running lockout
    // the table is SATURATED: a new address is refused fail-closed (as
    // locked out) until the earliest lockout ends, rather than counted
    // nowhere -- failing open would hand an attacker with more addresses
    // than the cap uncounted guesses. Only a peer that has already produced
    // kLimitsMaxAddresses lockouts can saturate it; loopback is never
    // subject to the token lockout.
    inline constexpr std::size_t kLimitsMaxAddresses = 4096;

    class DeviceChannelLimits
    {
    public:
        using TimePoint = std::chrono::steady_clock::time_point;

        // Seconds left on `address`'s pairing lockout (rounded up, >= 1), or
        // nullopt = not locked out.
        [[nodiscard]] std::optional<std::chrono::seconds> pairing_lockout_remaining(const std::string& address, TimePoint now);
        // One wrong pairing code from `address`. true = this failure was the
        // kPairingFailuresPerAddress-th inside kPairingFailureWindow and
        // STARTED a kPairingLockout lockout (the caller logs it once).
        [[nodiscard]] bool note_pairing_failure(const std::string& address, TimePoint now);

        // The same pair for bad or expired tokens from a non-loopback peer
        // (kBadTokensPerAddress in kBadTokenWindow -> kBadTokenLockout).
        [[nodiscard]] std::optional<std::chrono::seconds> token_lockout_remaining(const std::string& address, TimePoint now);
        [[nodiscard]] bool note_bad_token(const std::string& address, TimePoint now);

        // One request by device `device_id`: counted against
        // kDeviceRequestsPerWindow per fixed kDeviceRequestWindow. Limited
        // = refuse (429); LimitedFirst = refuse, and it is the first refusal
        // in this window (the caller logs it once). `retry_after` gets the
        // seconds until the window resets when refused.
        enum class Budget : std::uint8_t
        {
            Allowed,
            Limited,
            LimitedFirst,
        };
        [[nodiscard]] Budget admit_device_request(const std::string& device_id, TimePoint now, std::chrono::seconds& retry_after);

        // How many addresses each table holds (<= kLimitsMaxAddresses) --
        // read by a test flooding distinct addresses.
        [[nodiscard]] std::size_t pairing_addresses();
        [[nodiscard]] std::size_t token_addresses();

    private:
        struct Failures
        {
            std::deque<TimePoint> recent; // at most the threshold's count, oldest first
            std::optional<TimePoint> locked_until;
        };
        // One per-address table: the entries, and while every slot holds a
        // running lockout (see kLimitsMaxAddresses), when the earliest ends.
        struct AddressTable
        {
            std::unordered_map<std::string, Failures> entries;
            std::optional<TimePoint> saturated_until;
        };
        struct DeviceWindow
        {
            TimePoint window_start{};
            int requests = 0;
            bool refusal_logged = false;
        };

        [[nodiscard]] static std::optional<std::chrono::seconds> remaining(AddressTable& table, const std::string& key, TimePoint now);
        [[nodiscard]] static bool note_failure(AddressTable& table, const std::string& key, TimePoint now, int threshold,
            std::chrono::seconds window, std::chrono::seconds lockout);

        std::mutex mutex_;
        AddressTable pairing_;
        AddressTable tokens_;
        std::unordered_map<std::string, DeviceWindow> devices_;
    };

    // The daemon's OS-level
    // connection-health probe, distinct from the hang watchdog's
    // pool-saturation self-check (Server.cpp): stage 1 is a raw non-
    // blocking TCP connect() to `host:port` bounded by `timeout`, reporting
    // the Winsock error code itself (10055 WSAENOBUFS / 10048 WSAEADDRINUSE
    // = local ephemeral-port exhaustion, 10061 WSAECONNREFUSED, 10060
    // WSAETIMEDOUT = no accept in time). Stage 2 is a GET /healthz through
    // httplib, the full accept -> pool -> handler path. A stage-1 failure
    // with a healthy pool is exactly the "died at the TCP layer, never
    // reached a handler" shape seen when a launch proxy was lost.
    // run_http runs it every http_connect_probe_interval() and writes a
    // throttled server.log line on failure/slowness; exposed so a test can
    // call it directly. Off Windows, stage 1 is skipped (tcp_ok=true,
    // tcp_skipped=true).
    struct HttpConnectProbeResult
    {
        bool tcp_ok = false;
        bool tcp_skipped = false;
        int tcp_error = 0; // Winsock error code when !tcp_ok
        long long connect_ms = 0;
        bool http_ok = false;
        std::string http_error; // httplib::to_string(error) or "HTTP <status>" when !http_ok
        long long http_ms = 0;
    };
    [[nodiscard]] HttpConnectProbeResult probe_http_connection(
        const std::string& host, int port, std::chrono::milliseconds timeout);
    [[nodiscard]] std::chrono::milliseconds http_connect_probe_interval();
    void set_http_connect_probe_interval_for_test(std::chrono::milliseconds interval); // 0 = restore the 30 s default

    // The swap-safe
    // owner of the embedding provider. Previously the provider was a
    // unique_ptr resolved once at startup and handed out as a raw pointer;
    // a Settings change needed a restart. Now:
    //
    //  * The current configuration is an immutable Snapshot published as a
    //    shared_ptr<const Snapshot>. snapshot() copies that shared_ptr under
    //    a short mutex; publish() swaps it under the same mutex. The mutex
    //    is NEVER held across a network call, a DB call, or a provider's
    //    destruction (publish() returns the previous snapshot so it dies in
    //    the caller, outside the lock).
    //  * INVARIANT: every raw `const Embedding::Provider*` Kaarne hands out
    //    is backed by a shared_ptr copy that outlives its user — the per-
    //    call ToolDeps::provider_keepalive, the keep-alive stored next to a
    //    queued DirectoryIndexJob/RemoteIngestJob (Server.hpp's queue
    //    states), or a query worker's own capture below. A swap therefore
    //    never frees a provider that a call, a queued or running index job,
    //    or an abandoned query embed is still using; the old provider dies
    //    when its last user lets go.
    //  * embed_query() is the bounded query embed for search:
    //    it runs provider.embed() on a worker thread that owns a
    //    snapshot keep-alive, waits at most Options::query_timeout, and
    //    keeps a per-generation breaker: after a failure (or timeout) query
    //    embeds for that provider generation answer "semantic unavailable"
    //    immediately for Options::failure_cooldown, and while a timed-out
    //    embed is still running no second one is started — no retry storm
    //    against a down server. A late success closes the breaker; a
    //    publish() resets it (a new provider gets a fresh chance). Workers
    //    are joined only by the destructor (never under any lock), so
    //    shutdown can wait for an abandoned embed up to the provider's own
    //    HTTP read timeout.
    class EmbeddingProviderHolder
    {
    public:
        struct Snapshot
        {
            std::shared_ptr<const Embedding::Provider> provider; // null: no provider
            std::string source = "none";                          // "db_role" | "env" | "none"
            std::string backend;                                  // "http" | "ollama" | "" when none
            std::string model;
            std::size_t dimensions = 0;
            std::string base_url;
            bool allow_remote = false;
            std::string config_error; // a config was found but the provider could not be built from it
            std::uint64_t generation = 0;
            std::string loaded_at; // ISO-8601 UTC, set by publish()
        };

        struct Health
        {
            std::optional<std::string> last_error;    // most recent query-embed failure of the CURRENT generation
            std::optional<std::string> last_error_at; // ISO-8601 UTC
            bool last_attempt_failed = false;         // the breaker is open (or would reopen on the next failure)
            bool cooling_down = false;                // inside failure_cooldown right now
            std::size_t workers_in_flight = 0;        // query embeds still running (incl. abandoned ones)
        };

        struct Options
        {
            std::chrono::milliseconds query_timeout{3000};
            std::chrono::milliseconds failure_cooldown{30000};
        };

        EmbeddingProviderHolder();
        explicit EmbeddingProviderHolder(Options options);
        ~EmbeddingProviderHolder();
        EmbeddingProviderHolder(const EmbeddingProviderHolder&) = delete;
        EmbeddingProviderHolder& operator=(const EmbeddingProviderHolder&) = delete;

        [[nodiscard]] std::shared_ptr<const Snapshot> snapshot() const;

        // Swaps `next` in (assigning its generation and loaded_at) and
        // resets the breaker. Returns the snapshot it replaced.
        std::shared_ptr<const Snapshot> publish(Snapshot next);

        // The bounded query embed described above. `snap` is the snapshot
        // the caller took (its provider stays alive for the worker).
        [[nodiscard]] QueryEmbedResult embed_query(const std::shared_ptr<const Snapshot>& snap, std::string_view text);

        [[nodiscard]] Health health() const;

    private:
        struct Worker;
        void record_outcome_locked(std::uint64_t generation, const QueryEmbedResult& outcome);
        void on_worker_finished(const std::shared_ptr<Worker>& worker);

        Options options_;
        mutable std::mutex mutex_;
        std::shared_ptr<const Snapshot> current_;
        std::uint64_t next_generation_ = 1;
        std::optional<std::chrono::steady_clock::time_point> failed_at_;
        std::optional<std::string> last_error_;
        std::optional<std::string> last_error_at_;
        std::vector<std::shared_ptr<Worker>> workers_;
    };

    // The reap
    // thread's (Server::run_periodic_worktree_reap) schedule, made LIVE.
    // The run interval is re-read from `interval_source` before EVERY
    // wait (production: Orchestrator::reap_run_interval(), i.e. config.json
    // / KAARNE_REAP_RUN_INTERVAL_HOURS), so a change takes effect without a
    // restart:
    //   - notify_settings_changed() (the admin PUT /api/instance/reap-
    //     settings route calls it after writing config.json) wakes the
    //     waiter at once; it re-reads the interval and re-arms -- the next
    //     sweep is due at last_sweep + NEW interval (immediately when that
    //     is already in the past);
    //   - a change made elsewhere (the CLI, a hand edit) is picked up at
    //     the next natural wake, at most min(session_tick_cap, interval)
    //     later -- the session-age tick wakes the thread at least that
    //     often. No busy-poll anywhere: every wait is a condition-variable
    //     wait_until on the earliest deadline, interruptible by stop_token.
    // Three passes, the same three the thread always had:
    //   sweep       -- reap_worktrees + build budget: start + I, then every I
    //   session_age -- start + first_delay, then every min(cap, I)
    //   quick_chat  -- start + first_delay, then every I
    // LOCKING: mutex_ is a leaf lock. interval_source_ (file IO) is called
    // with NO lock held; notify_settings_changed() takes mutex_ only to
    // bump the generation. Nothing under mutex_ calls out.
    class ReapScheduler
    {
    public:
        using Clock = std::chrono::steady_clock;

        struct Due
        {
            bool sweep = false;
            bool session_age = false;
            bool quick_chat = false;
            // request_reclaim() asked for one reclaim tick now (the free-space
            // floor was breached); no other pass is implied.
            bool reclaim = false;
        };

        ReapScheduler(std::function<Clock::duration()> interval_source, Clock::duration first_delay, Clock::duration session_tick_cap);

        ReapScheduler(const ReapScheduler&) = delete;
        ReapScheduler& operator=(const ReapScheduler&) = delete;

        // Wake the waiter: it re-reads the interval and re-arms. Never blocks on IO.
        void notify_settings_changed();

        // Ask for one reclaim tick at once -- the next
        // wait_next() returns with Due::reclaim set (coalesced: several requests before it = one tick).
        // Never blocks on IO; any thread.
        void request_reclaim();

        // Blocks until at least one pass is due and returns which, or
        // std::nullopt once `stop_token` is triggered.
        [[nodiscard]] std::optional<Due> wait_next(std::stop_token stop_token);

        // The interval the most recent wait armed with (0 before the first wait).
        [[nodiscard]] Clock::duration current_interval() const;
        // Bumped by every notify_settings_changed().
        [[nodiscard]] std::uint64_t generation() const;
        // How many settings-change wakes re-armed a wait.
        [[nodiscard]] std::uint64_t rearm_count() const;

        // When each pass is next due: the SAME
        // formula wait_next() arms with, from the same anchors, with the
        // interval re-read from interval_source (no lock held for that read).
        // A settings PUT therefore shows its new next-run time at once, without
        // depending on when the waiting thread gets round to re-arming.
        struct Deadlines
        {
            Clock::time_point sweep;
            Clock::time_point session_age;
            Clock::time_point quick_chat;
            Clock::duration interval{};
        };
        [[nodiscard]] Deadlines peek() const;

    private:
        // The deadlines for `interval` from the current anchors. mutex_ held.
        [[nodiscard]] Deadlines deadlines_locked(Clock::duration interval) const;

        std::function<Clock::duration()> interval_source_;
        Clock::duration first_delay_;
        Clock::duration session_tick_cap_;
        Clock::time_point start_;
        mutable std::mutex mutex_;
        std::condition_variable_any cv_;
        std::uint64_t generation_ = 0;
        std::uint64_t rearms_ = 0;
        Clock::duration current_interval_{};
        Clock::time_point last_sweep_;
        Clock::time_point last_session_;
        Clock::time_point last_quick_;
        bool session_first_ = true;
        bool quick_first_ = true;
        bool reclaim_requested_ = false;
    };

    // The next reap
    // run: the earliest deadline among the passes that would actually DO
    // something (session_age / quick_chat are no-ops while the unattended
    // reapers are off, so with them off the next run is the next sweep), and
    // which passes are due at that instant.
    struct NextReapRun
    {
        ReapScheduler::Clock::time_point at;
        ReapScheduler::Due passes;
    };
    [[nodiscard]] NextReapRun next_reap_run(const ReapScheduler::Deadlines& deadlines, bool session_age_on, bool quick_chat_on);

    // The reap run log, behind one small
    // interface so the store can be swapped (DB table
    // today; an append-only file would be another implementation of this).
    // Implementations never throw; a failed write is logged and the reap
    // itself goes on (a run log must never stop a reap).
    class ReapRunSink
    {
    public:
        virtual ~ReapRunSink() = default;
        // The START record; nullopt = it could not be written (finish is then skipped).
        [[nodiscard]] virtual std::optional<std::int64_t> begin(
            std::string_view kind, std::string_view trigger, const Storage::ReapRunSettings& settings) = 0;
        // The END record (status ok|error|interrupted), then the retention prune.
        virtual void finish(
            std::int64_t id, std::string_view status, const Storage::ReapRunCounts& counts, std::int64_t duration_ms,
            std::string_view error_text) = 0;
        // Boot: a run a dead daemon left 'running' becomes 'interrupted'.
        virtual void recover_interrupted() = 0;
    };

    // The production sink: Storage/ReapRunStore through the WriteQueue (the
    // reap thread holds no dispatch_mutex_, and is joined before the queue's
    // stop_and_drain, so a submit().get() from it is always serviced).
    class WriteQueueReapRunSink final : public ReapRunSink
    {
    public:
        // `log` receives one line per failed write (production: the daemon's
        // lifecycle log); empty = silent.
        explicit WriteQueueReapRunSink(Storage::WriteQueue& queue, std::function<void(std::string_view)> log = {}) :
            queue_(queue), log_(std::move(log))
        {
        }
        [[nodiscard]] std::optional<std::int64_t> begin(
            std::string_view kind, std::string_view trigger, const Storage::ReapRunSettings& settings) override;
        void finish(
            std::int64_t id, std::string_view status, const Storage::ReapRunCounts& counts, std::int64_t duration_ms,
            std::string_view error_text) override;
        void recover_interrupted() override;

    private:
        void log(const std::string& line) const
        {
            if (log_)
            {
                log_(line);
            }
        }
        Storage::WriteQueue& queue_;
        std::function<void(std::string_view)> log_;
    };

    // What one pass of a reap run did. ran=false: the pass was off (its own
    // settings said so) and did nothing. counts.errors counts failed entries;
    // `errors` carries messages (each one also counts as one error).
    struct ReapPassOutcome
    {
        bool ran = true;
        Storage::ReapRunCounts counts;
        std::vector<std::string> errors;
    };

    // The three passes of one scheduler wake (Server::run_periodic_worktree_
    // reap's own lambdas in production; stand-ins in tests). An empty function
    // is a pass that did nothing.
    struct ReapPassRunners
    {
        std::function<ReapPassOutcome()> quick_chat;
        std::function<ReapPassOutcome()> session_age;
        std::function<ReapPassOutcome()> sweep;
    };

    struct ReapRunContext
    {
        Storage::ReapRunSettings settings;
        bool session_age_on = false; // session_reap_enabled && session_reap_after_hours > 0
        bool quick_chat_on = false;  // session_reap_enabled && quick_chat_scratch_reap_days > 0
        std::string trigger = "scheduled";
    };

    struct ReapWakeResult
    {
        std::optional<std::int64_t> run_id; // nullopt = nothing recorded (every due pass was off, or the START write failed)
        std::string kind;                   // the recorded passes, '+'-joined
        std::string status;                 // ok | error | interrupted ("" when nothing was recorded)
        Storage::ReapRunCounts counts;
        bool stopped = false; // should_stop fired between passes -- the caller returns
    };

    // The seam the reap thread runs every wake
    // through: one RUN = one wake whose due passes include at least one that
    // is ON. Writes the START record, runs the due passes in the thread's own
    // order (quick_chat, session_age, sweep), sums their outcomes and writes
    // the END record (interrupted when should_stop fires between passes). A
    // wake whose due passes are all off still calls them (they log "off") but
    // records nothing. The passes themselves -- what is stale, what is
    // deleted -- are the caller's; this only counts.
    [[nodiscard]] ReapWakeResult run_recorded_reap_wake(
        const ReapScheduler::Due& due, const ReapPassRunners& passes, const ReapRunContext& context, ReapRunSink& sink,
        const std::function<bool()>& should_stop);

    // The storage.backup.* settings
    // as THIS server's backups run them. `anchor_path` is the path the backup
    // dir default is derived from (the sqlite file, or for a server backend the
    // file a SQLite daemon would open: the instance root). `server_backend` is
    // the live backend's registry name for a server-backend Server, "" for a
    // file-backed one. "" = resolve_backup_settings(anchor_path) unchanged; a
    // server backend is never offered the built-in online copy (there is no
    // local file to copy), whatever storage.backend in env/config.json says --
    // only the command hook runs, and its timer defaults off as on any
    // backend without a built-in copy.
    [[nodiscard]] Orchestrator::BackupSettingsResolution resolve_server_backup_settings(
        const std::string& anchor_path, std::string_view server_backend);

    // Owns the stdio JSON-RPC read loop, method dispatch, and the one
    // storage connection every Storage:: tool call shares.
    class Server
    {
    public:
        // Construction can genuinely fail now (opening/initializing the
        // storage database) — the factory + private-constructor convention
        // was already in place for exactly this moment.
        //
        // Keep the existing optional-path API for callers outside this cut.
        // A StorageConfig explicitly bypasses environment path resolution.
        static std::expected<Server, Error> create(std::optional<std::string_view> database_path = std::nullopt);
        static std::expected<Server, Error> create(const Storage::StorageConfig& storage_override);

        // Out-of-line (defined in Server.cpp, where Threadix::Threadpool is
        // complete) rather than left implicit — an implicitly-generated
        // destructor would need to be instantiated wherever a Server is
        // destroyed (e.g. main.cpp), which doesn't include the real
        // Threadpool header and would fail to compile `delete` on an
        // incomplete type.
        //
        // A user-declared destructor suppresses implicit move-constructor/
        // move-assignment generation entirely (not just leaves them
        // deleted) — and Server::create() returns a Server by value, which
        // needs one. So both are declared here and `= default`ed out-of-line
        // too, right next to the destructor, for the same reason.
        //
        // The clean-shutdown pass: this
        // is now also where the shutdown-path final drain and the
        // explicit, logged database close happen — see the definition's
        // own comment (Server.cpp) for the full "stop the DB-touching
        // background threads first, THEN drain, THEN close" sequencing and
        // why doing it here (in the destructor's own BODY, which runs
        // before any member starts auto-destructing) makes a live
        // agent_session_registry_/dispatch_mutex_/db() available to that
        // work without needing to reorder this class's member declarations
        // at all.
        ~Server();
        Server(Server&&) noexcept;
        Server& operator=(Server&&) noexcept;

        // Blocking read-eval-print loop over stdin/stdout. Returns a process
        // exit code (0 on clean stdin EOF).
        int run();

        // Blocking HTTP transport (2025-06-18's
        // Streamable HTTP, deliberately not the heavier 2026-07-28
        // revision): `POST /mcp` calls the exact same `dispatch()` the
        // stdio loop above uses; `GET /mcp` -> 405 (spec-permitted: "does
        // not offer an SSE stream at this endpoint"); `GET /healthz` -> 200,
        // unauthenticated, for a container health check. Implemented in
        // HttpServer.cpp, not Server.cpp — httplib.h is a heavy vendored
        // header (see the include-policy note near the top of this file) and `run()`
        // above needs none of it.
        //
        // `bind_address` is NOT validated against loopback here — that's
        // deliberate for this step (loopback
        // HTTP, no auth). There is no bearer-token check yet
        // (not built), so an unauthenticated MCP server reachable from
        // anywhere but 127.0.0.1 would be a real hole; main.cpp is what
        // currently enforces loopback-only by never passing anything else
        // in. When auth lands, THIS is where "bind_address
        // becomes a required, unvalidated-by-default CLI argument" gets
        // revisited — not before.
        //
        // `stop_token`, when stoppable, lets a caller (a test, or a future
        // graceful-shutdown path) unblock the listen loop from another
        // thread via `stop_source.request_stop()` — no polling: a
        // std::stop_callback registered before listen() begins fires
        // `httplib::Server::stop()` synchronously on whichever thread calls
        // request_stop(). Defaults to a non-stoppable token (never fires),
        // matching main.cpp's normal "run forever" usage.
        //
        // `on_bound`, when given, is invoked once with the actual bound
        // port immediately after a successful bind and before the blocking
        // listen loop starts — the only way a caller can learn the real
        // port when `port == 0` ("bind to any available port"), which is
        // how tests avoid hardcoding a port number that might already be in
        // use.
        int run_http(
            std::string_view bind_address,
            int port,
            std::stop_token stop_token = {},
            const std::function<void(int)>& on_bound = nullptr);

        // The LAN scope this Server's listener
        // applies. Unset, run_http reads KAARNE_LAN_SCOPE itself (an invalid
        // value makes run_http refuse to listen); set, it wins over the
        // environment -- how a test runs a `mobile` listener without
        // mutating the process-wide environment other concurrent cases
        // read. Call before run_http. DeviceRoutes.cpp.
        void set_lan_scope(LanScope scope);

        // The bind-address
        // split, observable. record_http_addresses is what run_http calls
        // right after a successful bind (production calls it nowhere else;
        // a test may call it on a Server that is NOT listening, so a
        // wildcard bind is checked without a real 0.0.0.0 listener). The
        // two reads: the address local clients are handed (http_bind_ --
        // loopback for a wildcard bind) and the real bind (http_listen_url_,
        // /api/status's `bind`). Empty until recorded. Same unlocked-read
        // argument as the members themselves: read after on_bound.
        void record_http_addresses(std::string_view bind_address, int bound_port);
        [[nodiscard]] const std::string& http_local_client_url() const { return http_bind_; }
        [[nodiscard]] const std::string& http_listen_url() const { return http_listen_url_; }

        // Every route run_http registered, as
        // sorted `METHOD pattern` lines (sorted_route_lines, RouteTable.hpp).
        // Written before on_bound fires; read after on_bound, like the two above.
        // Empty until run_http registers its routes.
        [[nodiscard]] const std::vector<std::string>& http_route_table() const { return http_route_table_; }

        // Test seams (production never calls them). Per Server,
        // never process-wide, so concurrent cases cannot see each other's:
        //   set_peer_address_for_test: every request is treated as coming
        //     from `address` (empty = the real socket peer again) -- the LAN
        //     scope check, the loopback-only pairing-code route, and the
        //     lockouts all read the peer through peer_address().
        //   set_device_clock_for_test: the clock the phone channel's limits
        //     and pairing-code expiry read (empty = steady_clock::now).
        void set_peer_address_for_test(std::string address);
        void set_device_clock_for_test(std::function<std::chrono::steady_clock::time_point()> clock);
        //   set_org_chart_clock_for_test: pins the unix second the org chart routes read the budget's UTC day
        //     from (GET .../org-charts/:name `live`); 0 = the real clock again.
        void set_org_chart_clock_for_test(std::int64_t unix_seconds) noexcept { org_chart_clock_pin_->store(unix_seconds); }
        //   http_denied_keys_for_test: how many throttle keys the 401/403
        //     log funnel holds for this Server (http_denied_key_count) --
        //     a test proves a path scan does not grow it.
        [[nodiscard]] std::size_t http_denied_keys_for_test();

        // Storage::any_active_principal_exists against this Server's own
        // db() — the concrete gate before main.cpp
        // may ever bind run_http to anything but loopback ("refuse
        // non-loopback binding unless a principal exists"). A thin
        // pass-through rather than exposing db() itself: main.cpp has no
        // other reason to reach into Server's storage, and this keeps that
        // true.
        [[nodiscard]] std::expected<bool, Error> has_active_principal();

        // One entry per tool: name, description, and JSON Schema (all three
        // consumed by tools/list) plus the handler tools/call dispatches to
        // — a single source of truth so a tool can never be listed but
        // undispatchable, or vice versa (this replaced a hand-written tools/list array and a
        // parallel handle_tools_call if-chain once there were six tools).
        // `handler` is std::function rather than a uniform member-function
        // pointer type specifically because handle_ping_tool's signature
        // genuinely differs (it can't fail, so it skips std::expected) —
        // wrapping it in a lambda here costs one allocation-free adapter,
        // not a signature change to a handler that has no reason to return
        // an Error it can never produce.
        //
        // Public, along with tool_registry() below: the encapsulation being
        // protected here would protect nothing — there is no invariant to violate. tool_registry() is a
        // pure function of a static local; making it reachable is what lets
        // tests assert on tools/list's exact JSON shape for the first time
        // (a prerequisite for ever migrating the wire format)
        // and call a handler directly against a temp-database Server.
        // Handlers are free functions taking
        // ToolDeps& instead of a private-member Server& — each tool file
        // is independently unit-testable against an in-memory Database and
        // knows nothing about Server's own existence.
        using ToolHandler = std::function<std::expected<nlohmann::json, Error>(ToolDeps&, const nlohmann::json&, const CallContext&)>;

        // One entry per `action` value of
        // an action-dispatched tool. Replaces the per-tool
        // min_role_for_arguments lambdas —
        // the same per-action role override, but as data the generic
        // dispatcher and enforce_role both read, plus a per-action
        // handler so a grouped tool's monolithic switch body splits into
        // one small function per action.
        struct ToolAction
        {
            std::string_view name; // "export", "touch", "dirty", ...

            // Per-action floor; nullopt = the tool's own min_role applies.
            std::optional<Storage::Role> min_role;

            // As data: true refuses HTTP transport for
            // this one action with an honest generated error (the tool
            // stays transport-agnostic for its other actions).
            // `stdio_only_hint`, when set, is appended to that error to
            // point the caller at the transport-appropriate alternative.
            bool stdio_only = false;
            std::string_view stdio_only_hint;

            ToolHandler handler;
        };

        struct Tool
        {
            std::string_view name;
            std::string_view description;
            nlohmann::json input_schema;
            // The two static handlers (ping, parse) take ToolDeps& for a
            // uniform signature but simply ignore it. For an
            // action-dispatched tool this is make_action_dispatcher(...)
            // over the same `actions` list below — one dispatch path
            // whether a caller goes through handle_tools_call or invokes
            // the handler directly (tests do).
            ToolHandler handler;

            // nullopt = no role required at all (just `ping` — it touches
            // no storage, so "authenticated is enough"). The role table, made data on
            // the registry instead of a table in a document,
            // per-ACTION for the grouped tools: viewer =
            // search/graph/parse/index(status|cancel|stale)/session(digest|
            // recall); contributor += index(file|directory|dirty)/remember/
            // memory(export)/session(touch); maintainer +=
            // index(forget)/memory(import).
            std::optional<Storage::Role> min_role;

            // Non-empty for action-dispatched tools (memory, session, and
            // index). enforce_role reads the matching entry's
            // min_role as the effective requirement; unknown/missing
            // `action` falls back to the tool floor here and the handler
            // produces the real InvalidParams error.
            std::vector<ToolAction> actions;
        };
        [[nodiscard]] static const std::vector<Tool>& tool_registry();

        // Builds the ToolHandler for an action-dispatched tool: requires a
        // string `action` argument, matches it against `actions` (both
        // failure messages honestly list every valid action), enforces
        // any per-action stdio_only transport constraint, and calls the
        // matched entry's handler. Role enforcement deliberately does NOT
        // happen here — that stays enforce_role's job at the
        // handle_tools_call gate, exactly where it happens for every
        // plain tool (and direct handler invocation keeps bypassing it,
        // which is what tests rely on).
        [[nodiscard]] static ToolHandler make_action_dispatcher(std::string_view tool_name, std::vector<ToolAction> actions);

        // The per-call gates handle_tools_call runs before
        // ANY tool handler — enforce_allowed_tools (the calling session's
        // own profile allowedTools, keyed on `own_agent_session_id`) then
        // enforce_role (the principal's role floor, the matched action's
        // own min_role) — as one callable, so a handler that re-enters
        // another tool's handler by name (session(action="message",
        // to=<sessionId>) -> orchestrator send) passes the SAME gates, with
        // the SAME refusal text, a direct call to that tool would. `db` and
        // `own_agent_session_id` are ToolDeps::db / ToolDeps::
        // own_agent_session_id — Server::tool_deps() binds them to db() and
        // own_agent_session_id_, exactly what handle_tools_call passes.
        // Reads db only (get_agent_session, find_agent_profile_by_name,
        // highest_role): no write queue, no AgentSessionRegistry.
        [[nodiscard]] static std::expected<void, Error> enforce_tool_call_gates(
            Storage::Database& db, const std::optional<std::string>& own_agent_session_id, const Tool& tool,
            const nlohmann::json& arguments, const CallContext& context);

        // Builds a ToolDeps wired to this Server's own real members — the
        // same one handle_tools_call itself builds for real dispatch
        // (including a genuine background jthread via spawn_background_job,
        // not a stub). Exists so tests can call a Tool::handler directly
        // (bypassing JSON-RPC framing) while still getting production
        // behavior — same "no invariant here worth hiding from tests"
        // reasoning as tool_registry()/Tool being public.
        [[nodiscard]] ToolDeps tool_deps();

        // re-resolves the embedding configuration (the
        // `embeddings` role default first, KAARNE_EMBEDDING_* env second —
        // exactly the startup order) and publishes the result, replacing
        // the live provider without a restart. No network call: building a
        // provider only validates its config. Reads db() (a handful of
        // rows), so a caller off the dispatch path must hold
        // dispatch_mutex_ the same way any other db() reader does; route
        // handlers already do. The replaced snapshot is released after the
        // holder's lock is dropped; the old provider itself lives on until
        // its last in-flight user (a call, a queued/running job, a query
        // worker) lets go.
        std::shared_ptr<const EmbeddingProviderHolder::Snapshot> reload_embedding_provider(std::string_view reason);

        // The live holder: /api/status reads it; tests publish
        // in-process fake providers through it.
        [[nodiscard]] EmbeddingProviderHolder& embedding_provider_holder() { return *embedding_holder_; }

        // write_queue_ is now constructed eagerly in
        // Server's own constructor (write_queue_'s own comment, below) —
        // there is no lazy "first real use" left to guard, so this is just
        // `*write_queue_`. Kept as a named accessor (rather than inlining
        // `*write_queue_` at every call site) purely for readability/
        // symmetry with db() just below.
        //
        // Moved from private to public (same "no invariant
        // here worth hiding from tests" reasoning as tool_deps() just
        // above) so the new SSE-ordering test
        // (tests/api_routes_sse_ordering_test.cpp) can enqueue a job
        // directly on the SAME WriteQueue this server's own routes use,
        // deterministically reproducing "a write is still queued, not yet
        // committed, when the SSE provider decides to close" without
        // depending on real process/OS timing. No other call site's
        // behavior changes — every production caller already reached this
        // through a member function on `this`, where visibility never
        // mattered.
        [[nodiscard]] Storage::WriteQueue& write_queue()
        {
            return *write_queue_;
        }

        // The runner of phased jobs (null only for a Server that never went through
        // create()). Public so the job kinds and the tests register a JobKind on it. JobRoutes.cpp.
        [[nodiscard]] Storage::JobRunner* job_runner();

        // ---- TEST SEAMS (determinism rework) ----
        // No production caller sets any of these; every one defaults to
        // "off" and leaves production behavior exactly as it was. They
        // replace fixed-duration sleep knobs (the TEST_RESUME_KILL_EXTRA_
        // WAIT_MS and TEST_INTERRUPT_RESPAWN_RESTART_EXTRA_WAIT_MS variables) that
        // held a respawn window open for N ms and HOPED a real periodic
        // tick landed inside it: under load the tick either missed, or —
        // the actual observed red — fired BEFORE the route under test even
        // started, reaping a fast-exiting stand-in session by the ordinary
        // natural-exit path the test never meant to exercise.
        //
        // What one manual drain tick saw (run_transcript_drain's own
        // natural-exit reap, Server.cpp): every session id the pass reaped
        // as Exited, and the subset whose try_cleanup_worktree was skipped
        // because respawn_in_flight_session_ids_ held it.
        struct TranscriptDrainTickReport
        {
            std::vector<std::string> exited_ids;
            std::vector<std::string> skipped_respawn_in_flight;
            // What this tick's context-
            // rotation pass did (manual-tick mode runs it on every tick).
            Tools::ContextRotationPassReport context_rotation;
            // What this tick's wake pass did.
            Tools::WakePassReport wake;
            // What this tick's auto-resume pass did.
            Tools::ApiResumePassReport api_resume;
            // The stale-running-row pass (manual-tick mode runs it on every tick).
            bool stale_running_ran = false;
            std::vector<std::string> stale_running_closed;
            std::vector<std::string> stale_running_no_identity;
            // What ended this tick early -- the exception's what() ("std::bad_alloc", ...) caught at
            // the drain loop's boundary, after the unwind released dispatch_mutex_. Empty for a tick that finished.
            std::string failure;
        };

        // One wake pass, wired exactly as the tick wires it, on the
        // caller's thread and with the caller's own state (its injected clocks).
        // Callable from any thread that does NOT hold dispatch_mutex_.
        [[nodiscard]] Tools::WakePassReport run_wake_pass_for_test(Tools::WakeSchedulerState& state);
        // One auto-resume pass, wired exactly as the tick wires it, on the caller's
        // thread with the caller's own state (its injected clocks). Callable from any thread that does NOT hold
        // dispatch_mutex_.
        [[nodiscard]] Tools::ApiResumePassReport run_api_resume_pass_for_test(Tools::ApiResumeState& state);

        // Puts the background transcript-drain thread in manual-tick mode:
        // it still wakes every interval (so WATCHDOG-4's progress tripwire
        // sees it alive) but runs a drain/reap pass ONLY when
        // run_transcript_drain_tick_for_test() asks for one. Must be called
        // before the thread starts (before run()/run_http(), i.e. before a
        // test's RunningApiServer) — the thread reads the mode once.
        void set_transcript_drain_manual_ticks_for_test();

        // Asks the (manual-mode) drain thread for exactly one pass — the
        // SAME loop body production runs — and blocks until that pass has
        // completed, up to `timeout`. nullopt on timeout, or if manual mode
        // was never enabled. Callable from any thread that does NOT hold
        // dispatch_mutex_ (the pass takes it).
        [[nodiscard]] std::optional<TranscriptDrainTickReport> run_transcript_drain_tick_for_test(
            std::chrono::milliseconds timeout);

        // `hook` runs inside every MANUAL drain tick while that tick holds
        // dispatch_mutex_ (just before the natural-exit worktree cleanup, where a std::bad_alloc was
        // once thrown). A hook that throws proves the loop boundary: the tick ends with `failure` set, the mutex free, and
        // the thread alive for the next tick. Empty function = no hook. Callable from any thread.
        void set_transcript_drain_fault_hook_for_test(std::function<void()> hook);

        // `hook(site)` runs inside the push tick's pass ("push-tick") and inside each startup-resume
        // candidate ("startup-resume"), in both cases while dispatch_mutex_ is held. It also runs as
        // "push-tick-publish" -- after the scan, mutex released, only when the pass found pushes to publish -- so a throw
        // there proves the pass's pushes are carried to the next pass instead of lost. A hook that throws proves the
        // thread's loop boundary: the mutex is released by the unwind, that pass / candidate is skipped, the thread
        // goes on. Empty function = no hook. Callable from any thread. Also run by the
        // directory-index worker ("directory-index", no lock held) just before a job that passed the hold check runs.
        void set_background_fault_hook_for_test(std::function<void(std::string_view)> hook);

        // How many agent_session rows try_cleanup_worktree's running-sibling check has read in
        // this Server (both branches). It reads only OPEN rows (running, sleeping) -- never every session ever
        // recorded, which is what it hydrated under dispatch_mutex_ before.
        [[nodiscard]] std::uint64_t sibling_check_rows_read_for_test() const;

        // The background transcript-drain
        // tick's git step, exactly as run_transcript_drain runs it on its
        // `tick`'th pass (0-based) in a process whose daemon-ness is
        // `is_daemon_process` (the dashboard/HTTP daemon, not a stdio or
        // per-session sidecar -- ToolDeps::is_daemon_process). Runs with no
        // lock held, on the calling thread; DB access through `write_queue`
        // only. Public so the spawn-storm fixture drives the production
        // step itself, many simulated processes in one test.
        static void run_background_git_step(Storage::WriteQueue& write_queue, std::size_t tick, bool is_daemon_process);

        // GET /api/status's
        // `backgroundGit` object: per background git pass of THIS process
        // (configWatch, worktreeReap) its cadence, last run (time, duration,
        // git spawns, registrations vs distinct repos, result) and lifetime
        // totals, plus the process-wide run_git census by label
        // (Orchestrator::git_spawn_counts). Copies under leaf mutexes only.
        [[nodiscard]] static nlohmann::json background_git_status_json();

        // Invoked (if set) by POST .../resume inside its post-kill(),
        // pre-erase() window: this session's process is killed and
        // wait_for_exit() has returned, the registry still holds the entry,
        // the respawn mark is set, and dispatch_mutex_ is RELEASED. Invoked
        // (if set) by POST .../interrupt's auto-respawn inside its
        // erase()->restart() window (entry gone, mark set, dispatch_mutex_
        // released). Both run on the request's own handler thread; the
        // hook may block (e.g. drive a drain tick, or wait for an SSE poll
        // tick) but must not take dispatch_mutex_ itself. Set before the
        // server starts serving; never reassigned while it serves.
        using RespawnWindowTestHook = std::function<void(const std::string& session_id)>;
        void set_resume_kill_window_hook_for_test(RespawnWindowTestHook hook);
        void set_interrupt_respawn_restart_window_hook_for_test(RespawnWindowTestHook hook);

        // Invoked (if set) by GET .../events' close path — after its
        // drain_barrier()/grace re-check, immediately BEFORE it re-takes
        // dispatch_mutex_ to re-check the respawn mark and decide whether
        // to end the stream with ": session-closed". dispatch_mutex_ is NOT
        // held. Lets a test hold a viewer's "is this session over?"
        // decision until a respawn route under test is inside its window,
        // instead of racing that route's POST against the viewer's next
        // 200ms poll tick. Same set-before-serving rule as above.
        void set_sse_close_decision_hook_for_test(RespawnWindowTestHook hook);

        // Invoked (if set) by GET .../events' drain tick right
        // after its tick-time counters sync, inside `if (!chunk.empty())`,
        // WITH dispatch_mutex_ held — the hook must only signal (e.g. open a
        // gate a test parked on the write queue), never wait, take
        // dispatch_mutex_ or submit to the write queue. Same
        // set-before-serving rule as above.
        void set_sse_after_counters_sync_hook_for_test(RespawnWindowTestHook hook);

        // DISPATCH-MUTEX-7S: invoked (if set) at the start
        // of the read-only work-board routes' snapshot job (GET
        // /api/work/tasks, /ledger, /plans, /plans/:id, /questions) -- on the
        // write queue's writer thread, with the route's dispatch_mutex_
        // RELEASED. A test blocks in it to prove other requests are served
        // while a board read is in flight. Must not take dispatch_mutex_ or
        // submit to the write queue. Same set-before-serving rule as above.
        // The reads now run on snapshot_reader_
        // (a pooled reader connection, inside the read's own transaction, on
        // the request thread) -- the writer-queue job above is only the
        // fallback when no reader can serve (":memory:", a server backend, a
        // replaced database file). Same rules for the hook either way.
        void set_work_board_read_hook_for_test(std::function<void()> hook);

        // The seconds-since-epoch the polled work-board
        // routes' ETag time bucket is cut from (default: the system clock). A test
        // pins it so two polls never straddle a bucket edge. Set before serving.
        void set_work_board_etag_clock_for_test(std::function<std::int64_t()> clock);

        // The reader the work-board routes use;
        // null on a moved-from Server. Tests read its open/in-flight counts.
        [[nodiscard]] Storage::SnapshotReader* snapshot_reader_for_test() const { return snapshot_reader_.get(); }

        // Called by ~Server with "snapshot-reader-closed"
        // right after the reader pool closed and "database-closed" right after the
        // writer's close_now() -- the shutdown order a test pins. Must only record.
        void set_shutdown_step_hook_for_test(std::function<void(std::string_view)> hook);

        // Count of SSE poll ticks (GET .../events, any connection) whose
        // registry lookup found NO live process for their session — i.e.
        // ticks that landed in a "process absent" window such as an
        // interrupt-respawn's erase()->restart() gap. Lets a test wait for
        // "a viewer tick has really run inside the window" instead of
        // sleeping N ms and hoping. Incremented regardless of the respawn
        // mark, so it observes the window both with and without the guard.
        [[nodiscard]] std::uint64_t sse_ticks_without_live_process_for_test() const;

        // The reap schedule's generation --
        // bumped once per accepted PUT /api/instance/reap-settings (the
        // route's re-arm signal to the reap thread). 0 when no scheduler.
        [[nodiscard]] std::uint64_t reap_settings_generation_for_test() const;

        // The backup schedule the backup
        // thread and /api/storage/backup* share (null for a ":memory:" sqlite
        // Server;: a server backend gets a command-only one).
        [[nodiscard]] Storage::BackupScheduler* backup_scheduler_for_test() const;
        // Starts the backup thread exactly as Server::create does in the
        // dashboard/HTTP process -- for a test's own scratch database, which
        // never runs as that process. `runner` (when set) replaces the real
        // command runner. False (nothing started) for ":memory:" or when the
        // thread already runs.
        bool start_backup_service_for_test(Storage::BackupCommandRunner runner = {});
        // Fires inside GET /api/storage/backup, right before the
        // backup directory is listed, with dispatch_mutex_ RELEASED. A test blocks in it to prove other requests are
        // served while the file-system read of the route is slow (a multi-second stat of an in-progress copy). Must
        // not take dispatch_mutex_ or touch the database. Same set-before-serving rule as the hooks above.
        void set_backup_status_read_hook_for_test(std::function<void()> hook);
        // Seeds the build-census state with `census` and
        // runs one reclaim listing tick on `db` -- the reap thread's own step, without its schedule.
        // Returns the listing the tick stored (null when it stored none).
        [[nodiscard]] std::shared_ptr<const Orchestrator::ReclaimListing> run_reclaim_listing_tick_for_test(
            Storage::Database& db, Orchestrator::PersistedBuildCensus census);
        // The census refresher's floor step, once, with
        // `scheduler` (may be null) as the reclaim trigger. Returns the transition it saw
        // ("none" | "breached" | "recovered") and whether it asked for a reclaim tick.
        struct FreeSpaceFloorCheckForTest
        {
            std::string transition;
            bool reclaim_requested = false;
        };
        [[nodiscard]] FreeSpaceFloorCheckForTest run_free_space_floor_check_for_test(ReapScheduler* scheduler);

    private:
        // Starts backup_thread_ (run_backup_service) on
        // backup_scheduler_. Captures no `this` (Server is movable): only the
        // heap scheduler's pointer and the database path.
        void start_backup_service(Storage::BackupCommandRunner runner);
        // resolve_server_backup_settings for this Server (the
        // /api/storage/backup routes). A ":memory:" sqlite Server (no
        // scheduler) resolves against the daemon's own database path, as before.
        [[nodiscard]] Orchestrator::BackupSettingsResolution backup_settings_now() const;

        static std::expected<Server, Error> create_with_storage(std::optional<Storage::StorageConfig> storage_override);

        // Heap-allocated (Server is movable; mutex/cv/atomic are not) and
        // declared before transcript_drain_thread_ (see there) so it
        // outlives that thread.
        struct TestSeams
        {
            std::mutex mutex;
            std::condition_variable_any cv;
            bool manual_drain_ticks = false;
            std::uint64_t drain_ticks_requested = 0;
            std::uint64_t drain_ticks_completed = 0;
            TranscriptDrainTickReport last_drain_tick;
            std::function<void()> drain_tick_fault_hook;
            std::function<void(std::string_view)> background_fault_hook; // push-tick / startup-resume
            std::atomic<std::uint64_t> sibling_check_rows_read{0}; // Rows try_cleanup_worktree's sibling check read
            RespawnWindowTestHook resume_kill_window_hook;
            RespawnWindowTestHook interrupt_respawn_restart_window_hook;
            RespawnWindowTestHook sse_close_decision_hook;
            RespawnWindowTestHook sse_after_counters_sync_hook;
            std::function<void()> work_board_read_hook;
            std::function<void()> backup_status_read_hook;
            std::function<std::int64_t()> work_board_etag_clock;
            std::function<void(std::string_view)> shutdown_step_hook;
            std::atomic<std::uint64_t> sse_ticks_without_live_process{0};
        };
        std::unique_ptr<TestSeams> test_seams_ = std::make_unique<TestSeams>();

        explicit Server(Storage::Database db, EmbeddingProviderHolder::Snapshot initial_embedding);

        // The crash.log gap's sibling:
        // .kaarne/crash.log covers abnormal termination, but a normal run
        // left NO trail at all — a killed-vs-crashed process was
        // indistinguishable to whoever came back later (the same
        // gap that motivated crash.log itself). Deliberately
        // primitive, matching write_crash_line's own reasoning in
        // main.cpp: fopen/fprintf/fclose, no allocation-heavy machinery, a
        // best-effort append that silently gives up if even the
        // no-.kaarne/-directory fallback can't be opened. Requests stay out
        // of scope on purpose — this is a lifecycle trail (started/
        // stopped/why), not a request log. A private static method (not a
        // free function in an anonymous namespace) because it's called
        // from both Server.cpp (the stdio loop) and HttpServer.cpp (the
        // HTTP transport) — two TUs implementing the same class.
        static void write_lifecycle_log(std::string_view line);

        // The startup half of the daemon-coordinate
        // bootstrap fix (item A above covers every daemon-side spawn/
        // restart going forward; this covers rows that already existed
        // when THIS daemon process booted, e.g. after a daemon restart —
        // exactly the case where a revived root session's nested kaarne.exe never
        // saw a sidecar because nothing wrote one into its working dir
        // after the restart, only at ORIGINAL launch time). Called once
        // from run_http, right after http_bind_ is set (the first point
        // both it and daemon_proxy_token_ — set earlier in create() — are
        // known together); a no-op for the stdio transport, which never
        // calls run_http at all. Iterates every 'running' agent_session
        // row across every workspace this daemon may resume/interrupt-
        // respawn and best-effort writes <working_dir>/.kaarne/daemon.json
        // into each — same write_daemon_sidecar call, same "no-op when
        // both coordinates are empty" convention, as every other call
        // site. Bounded: skips rows with an empty working_dir or a
        // working_dir that doesn't exist on disk (never creates anything
        // beyond the `.kaarne` subdir write_daemon_sidecar itself makes),
        // and a write failure logs one lifecycle-log line and moves on —
        // this must never be fatal to startup.
        //
        // The per-session sweep
        // above only ever reaches directories that ARE some agent_session
        // row's own working_dir; the operator's own primary checkout
        // (C:\Projects\app) is never one of those (nobody orchestrator-
        // launches INTO it), so its own sidecar went stale across
        // multiple daemon restarts in one day before this fix. Two more
        // best-effort phases now run
        // after the sweep, in the .cpp's own header comment on the
        // function body: the daemon's own KAARNE_PROJECT_ROOT, and every
        // already-provisioned (has its own `.kaarne/`) Kaarne-linked
        // worktree under Orchestrator::central_worktrees_root() (a
        // bounded two-level walk, guarded by the exported
        // Orchestrator::is_kaarne_provisioned_linked_worktree check).
        // Neither phase replaces the sweep above — a quick-chat scratch
        // dir or an explicit workingDir outside both stays covered by the
        // sweep alone, exactly as before this task.
        void backfill_daemon_sidecars();

        // The "coordinates can go
        // stale mid-life" half of the daemon-coordinate bootstrap fix. The
        // backfill_daemon_sidecars item above and the earlier
        // fix only ever refresh the FILE on disk; nothing re-consulted it
        // once Server::create() had already cached nested_daemon_url_/
        // nested_daemon_token_ (their own comment: read once, at
        // construction, never touched again before this refresh) — so a
        // long-lived nested kaarne.exe that survives a daemon restart hands
        // dead coordinates down every orchestrator(launch) it performs for
        // the rest of its life. Re-reads the sidecar under THIS process's
        // own KAARNE_PROJECT_ROOT first, then KAARNE_REPO_ROOT — deliberately
        // NOT cwd (unlike Server::create()'s own bootstrap order in
        // read_daemon_sidecar, Server.cpp: a long-lived process's cwd is
        // not a reliable "where did provisioning put my sidecar" signal,
        // while these two env vars are fixed for the process's whole life,
        // the same reasoning tool_deps()'s own daemon_url/daemon_token
        // resolution already relies on). A no-op (returns false) when this
        // process has no own_agent_session_id_ at all (the daemon itself
        // has no sidecar to refresh from — its own coordinates are its own
        // http_bind_/daemon_proxy_token_, never sourced from a sidecar) or
        // when the sidecar has neither field. Updates nested_daemon_url_/
        // nested_daemon_token_ under nested_daemon_coords_mutex_ ONLY when
        // the freshly-read pair actually differs from what's cached, and
        // always logs "daemon-coords refreshed source=sidecar
        // changed=yes|no" (never the token itself) either way, so a live
        // acceptance recipe can grep this the same way it already greps
        // the startup "daemon-coords source=..." line. Returns true iff the
        // cached values actually changed.
        bool refresh_nested_daemon_coords();

        // Shared by
        // every AgentSessionRegistry erase()/restart() call site
        // (ApiRoutes.cpp) that tears down or replaces a live AgentProcess.
        // `drained` is whatever that call returned as still sitting in the
        // old process's own output_buffer, undrained, at that moment
        // (AgentSessionRegistry::erase/restart's own header comments) —
        // persisted here via Storage::append_transcript_event, the SAME
        // path the ordinary SSE drain loop already writes through, so a
        // buffered-but-unflushed chunk isn't silently discarded. Logs
        // unconditionally (who called, via `reason`, and how many bytes
        // were found) even when `drained` is empty — the common case, but
        // still worth a line, since "restart called, nothing was
        // buffered" is a materially different fact from "restart was
        // never called at all" the next time this needs investigating.
        // The transcript-append
        // write below now routes through WriteQueue::submit() (see
        // WriteQueue.hpp) instead of a raw db()/retry_on_busy pair — a
        // `Storage::WriteQueue&` replaces the old `Storage::Database& db`
        // parameter (db is no longer touched directly by this function at
        // all; every caller already has both db() and write_queue() through
        // `this`).
        static void log_and_persist_drained_output(
            Storage::WriteQueue& write_queue, const std::string& session_id, std::string_view reason,
            const std::string& drained);

        // Instrumentation: dispatch_mutex_ serializes EVERY request-
        // handling path in this process — stdio's own dispatch() below,
        // every HTTP route wrapped by ApiRoutes.cpp's authed()/
        // runner_authed(), and the SSE drain loop's own per-tick locks —
        // so one slow holder silently stalls every other in-flight caller
        // behind it. ToolsPermission.cpp's permission_prompt is a KNOWN
        // long-holder (blocks on a human clicking Allow/Deny while still
        // holding this same lock, by design — see its own comment) but
        // this timer is deliberately generic, not special-cased to it:
        // anything that wraps its lock acquisition in one of these times
        // itself the same way, so the NEXT unexpectedly-long hold (a slow
        // disk, a wedged query, a different tool nobody thought to
        // suspect) also gets named instead of requiring another blind
        // investigation. Threshold is generous — ordinary requests are
        // ms-scale per dispatch_mutex_'s own declaration comment below —
        // so this stays silent for the overwhelming common case.
        // A handler running under this
        // timer can exclude time it spent NOT actually holding the mutex —
        // via Mcp::UnlockForSlowIo (ToolDeps.hpp), the RAII paired with
        // this — every time it releases the SAME mutex mid-call to do slow
        // I/O that has nothing to do with db() (a human's permission click,
        // a process wait, a git subprocess, an HTTP probe, ...). Without
        // this, narrowing the lock around those sites would make THIS
        // timer's own diagnostic dishonest in the opposite direction it was
        // built to prevent: it would keep reporting the full wall-clock
        // duration of the call (including time the mutex was actually free
        // for someone else to take) as a "long hold", which is exactly the
        // false-positive noise this timer's own header comment
        // says it exists to avoid.
        //
        // Originally this excluded time was banked in ONE
        // Server-wide accumulator (`dispatch_unlocked_ms_`, since removed)
        // passed in as a pointer — but every real call site pointed at the
        // SAME member, so one thread's ScopedMutexHoldTimer constructor
        // resetting it to 0 on acquire could wipe out another still-
        // in-flight thread's own banked excluded time (proven live: a 900s
        // `orchestrator action=wait` call losing its excluded time to a
        // 2s-cadence background transcript-drain thread's own resets,
        // reporting heldMs≈wall-clock as a false positive). Now
        // `excluded_ms_` (below) is a member OWNED BY EACH
        // TIMER INSTANCE, reached via a thread_local pointer
        // (t_current_excluded_ms, below) instead of a caller-supplied
        // pointer — see the constructor's own comment for the full
        // reasoning. A timer with no in-scope UnlockForSlowIo caller (every
        // call site that never releases mid-hold, and every direct-handler
        // test) simply never has anything added to its own excluded_ms_,
        // which starts at 0 — this reproduces the old nullptr-excluded_ms
        // no-op behavior exactly.
        //
        // PUBLIC,
        // unlike everything else in this private: section — lets a doctest
        // construct this directly against a bare std::mutex with two real
        // threads (a nested class needs no enclosing Server instance to
        // construct) to prove the new long-wait line below actually fires.
        // Every existing call site (ApiRoutes.cpp, HttpServer.cpp,
        // Server.cpp — all Server member-function bodies, which already had
        // access to a private nested class regardless of this specifier) is
        // unaffected; this only widens who else can reach it.
        public:
        class ScopedMutexHoldTimer
        {
        public:
            // `started_at_` is declared FIRST (below) so it
            // is initialized before `lock_`'s own member-init blocks
            // waiting for the mutex — a member-initializer-list always runs
            // in DECLARATION order, not the order written here, so this
            // captures "construction began" before any wait even though it
            // is written after `lock_` in this list. `acquired_at_`
            // (declared after `lock_`) is therefore still exactly "the
            // instant the mutex was actually taken", unchanged from before
            // the holder slot.
            // `holder_slot`
            // is an OPTIONAL pointer to a Server-owned Storage::ActivityMarker
            // (Server::dispatch_holder_) that the hang watchdog thread reads
            // from, WITHOUT ever taking `mutex` itself, to answer "who has
            // dispatch_mutex_ right now, and since when." Every production
            // call site against the real dispatch_mutex_ (ApiRoutes.cpp,
            // HttpServer.cpp, Server.cpp's own dispatch()/background-
            // transcript-drain) now passes `&dispatch_holder_`. nullptr
            // (the default) reproduces prior behavior exactly, and is what
            // a doctest constructing this class directly against a bare
            // std::mutex (no Server, no slot to publish into) still gets.
            ScopedMutexHoldTimer(std::mutex& mutex, std::string label, Storage::ActivityMarker* holder_slot = nullptr)
                : started_at_(std::chrono::steady_clock::now()), lock_(mutex), label_(std::move(label)),
                  acquired_at_(std::chrono::steady_clock::now()), holder_slot_(holder_slot)
            {
                // `excluded_ms_` below is
                // now a member OWNED BY THIS INSTANCE, not a caller-supplied
                // pointer into a single Server-wide accumulator — the old
                // shared-member design let one thread's ScopedMutexHoldTimer
                // reset another thread's still-in-flight excluded-time
                // count to 0 the instant it acquired the mutex (see this
                // class's own git-blame for the false-positive this
                // produced: a 900s `orchestrator action=wait` call reporting
                // heldMs≈wall-clock because a 2s-cadence background
                // transcript-drain thread kept resetting the SAME shared
                // long long mid-call). Each timer now gets its own
                // zero-initialized accumulator, so no reset can ever step on
                // another thread's.
                //
                // `t_current_excluded_ms` (thread_local, declared below)
                // points whichever timer is CURRENTLY ACTIVE ON THIS THREAD
                // at `excluded_ms_` for the timer's whole lifetime, so
                // note_unlocked_ms() — called from UnlockForSlowIo's
                // destructor, which always runs on the same thread that
                // constructed the enclosing timer (the dispatch() ->
                // handle_tools_call -> handler -> UnlockForSlowIo call chain
                // is synchronous and single-threaded) — reaches the right
                // instance without any pointer threaded through ToolDeps.
                // Save/restore the previous value (rather than assuming
                // nullptr) as cheap insurance against any future nested
                // construction, even though this class isn't meant to nest
                // today.
                previous_excluded_ms_ = t_current_excluded_ms;
                t_current_excluded_ms = &excluded_ms_;

                // Same save/restore shape for
                // the thread-local dispatch LABEL, which UnlockForSlowIo
                // (ToolDeps.hpp) reads to name the slow-io span it opens —
                // most of its call sites pass no holder_slot, so this is
                // the only way a span learns which tool call/route it
                // belongs to.
                previous_dispatch_label_ = Storage::thread_dispatch_label();
                Storage::set_thread_dispatch_label(&label_);

                // A
                // Storage::ScopedRouteLabel opened on this thread while this
                // timer is alive writes its "METHOD /pattern" into route_,
                // which the long-hold/long-wait lines below append.
                previous_route_sink_ = Storage::thread_route_sink();
                Storage::set_thread_route_sink(&route_);

                // Same instant, same reasoning as before this task: the
                // mutex is genuinely held from here, so this is the correct
                // moment to publish who holds it — not before (still
                // waiting) and not lazily on first use.
                if (holder_slot_ != nullptr)
                {
                    holder_slot_->begin(label_);
                }

                // Holder binding: same save/restore shape
                // again, for {this mutex, this slot} — what a two-argument
                // UnlockForSlowIo (ToolDeps.hpp; ~200 call sites pass no
                // holder_slot) uses to clear and re-publish the slot for
                // its unlocked window. Set last, once the slot is
                // published, and always (a null slot masks any outer
                // timer's binding — this timer has nothing to publish).
                previous_dispatch_holder_ = thread_dispatch_holder();
                set_thread_dispatch_holder(DispatchHolderBinding{&mutex, holder_slot_});
            }
            ScopedMutexHoldTimer(const ScopedMutexHoldTimer&) = delete;
            ScopedMutexHoldTimer& operator=(const ScopedMutexHoldTimer&) = delete;
            ~ScopedMutexHoldTimer()
            {
                // Clear the holder slot FIRST,
                // before either check below — the hold is conceptually
                // over the instant this destructor begins running (the
                // actual std::mutex unlock happens a few instructions
                // later, via lock_'s own destructor or the explicit
                // unlock() in the long-hold branch below); the watchdog
                // only ever samples every few seconds, so this ordering
                // has no observable race for it, and clearing late would
                // risk a watchdog tick reading a holder that has, in
                // every way that matters, already released.
                if (holder_slot_ != nullptr)
                {
                    holder_slot_->end();
                }

                // Restore the previous thread_local value
                // (nullptr for every non-nested call site today) BEFORE
                // reading excluded_ms_ below — nothing after this point can
                // still be racing to add into this instance's accumulator
                // (see the constructor's own comment: everything that calls
                // note_unlocked_ms runs on this same thread, synchronously,
                // strictly before this destructor's own call chain unwinds
                // to here), so the order relative to the read below doesn't
                // matter for correctness, only for keeping the thread_local
                // pointer valid for as short a window as possible.
                t_current_excluded_ms = previous_excluded_ms_;
                Storage::set_thread_dispatch_label(previous_dispatch_label_);
                Storage::set_thread_route_sink(previous_route_sink_);
                set_thread_dispatch_holder(previous_dispatch_holder_);

                // The threshold both checks below use is now Storage::lock_trace_threshold_ms()
                // (env KAARNE_LOCK_TRACE_MS, default 1000) instead of a
                // hardcoded constant — unset, this changes nothing about
                // today's behavior; a test can set it to 10 to make either
                // line reproducible fast.
                const long long threshold_ms = Storage::lock_trace_threshold_ms();

                // The WAIT half of the evidence: 118 of 732
                // recorded long-hold events cluster at 16-18s with the
                // holder unnamed on the OTHER side of this same lock —
                // naming who was left WAITING that whole time is the
                // missing other half. Goes to the shared, root-resolved log
                // (append_lock_trace_log), not write_lifecycle_log below —
                // a nested kaarne.exe's own dispatch_mutex_ wait is only
                // useful correlated against the daemon's own timeline,
                // which its own per-worktree kaarne-server.log can never
                // provide.
                const auto waited_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(acquired_at_ - started_at_).count();
                if (waited_ms >= threshold_ms)
                {
                    Storage::append_lock_trace_log(
                        "dispatch_mutex long-wait label=\"" + label_ + "\" waitedMs=" + std::to_string(waited_ms) + pid_transport_suffix() + Storage::route_log_suffix(route_));
                }

                auto held_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - acquired_at_)
                                   .count();
                held_ms -= excluded_ms_.load(std::memory_order_relaxed);
                if (held_ms >= threshold_ms)
                {
                    // The log write itself is I/O
                    // (fopen/fprintf/fclose — Server::write_lifecycle_log)
                    // that has nothing to do with db() either, so it no
                    // longer runs while still holding the mutex — release
                    // first (unique_lock, unlike the old lock_guard, lets
                    // this be done manually and safely: its own destructor
                    // below is a no-op once owns_lock() is false).
                    lock_.unlock();
                    write_lifecycle_log(
                        "dispatch_mutex long-hold label=\"" + label_ + "\" heldMs=" + std::to_string(held_ms) + pid_transport_suffix() + Storage::route_log_suffix(route_));
                }
            }

            // Every process on the box (the HTTP daemon AND
            // every nested stdio kaarne.exe) appends to the SAME shared
            // server.log, so a bare long-hold/long-wait line could not say
            // whose dispatch_mutex_ it was — the daemon's (stalls every tool
            // call machine-wide) or one nested session's (stalls only that
            // session's own hook/tool traffic). Appended AFTER heldMs/waitedMs
            // so every existing `heldMs=` parser keeps working unchanged.
            // Same two values the `startup pid=… transport=…` and
            // `sqlite-write-hold pid=… transport=…` lines already report.
            [[nodiscard]] static std::string pid_transport_suffix()
            {
                return " pid=" + std::to_string(Storage::current_process_id()) + " transport=" + Storage::current_transport();
            }

            // What UnlockForSlowIo's destructor (ToolDeps.hpp)
            // and Server::unlock_dispatch_for_slow_io()'s own lambda both
            // call instead of touching a Server-owned accumulator directly —
            // routes the elapsed unlocked duration to whichever
            // ScopedMutexHoldTimer is currently active on THIS thread (see
            // the constructor's own comment for why a thread_local is
            // correct here), or drops it silently if none is (a
            // direct-handler test with no enclosing timer, matching the old
            // nullptr-excluded_ms no-op).
            static void note_unlocked_ms(std::chrono::milliseconds ms)
            {
                if (t_current_excluded_ms != nullptr)
                {
                    t_current_excluded_ms->fetch_add(ms.count(), std::memory_order_relaxed);
                }
            }

        private:
            std::chrono::steady_clock::time_point started_at_;
            std::unique_lock<std::mutex> lock_;
            std::string label_;
            std::chrono::steady_clock::time_point acquired_at_;
            std::atomic<long long> excluded_ms_{0};
            Storage::ActivityMarker* holder_slot_;
            std::atomic<long long>* previous_excluded_ms_ = nullptr;
            const std::string* previous_dispatch_label_ = nullptr;
            std::string route_;
            std::string* previous_route_sink_ = nullptr;
            DispatchHolderBinding previous_dispatch_holder_{};

            // Points at whichever
            // ScopedMutexHoldTimer is currently alive ON THIS THREAD, so
            // note_unlocked_ms (static, above) can reach the right
            // instance's own excluded_ms_ without a pointer threaded
            // through ToolDeps/Server. Defined out-of-line once, in
            // Server.cpp. nullptr on a thread that has never constructed
            // one of these.
            static thread_local std::atomic<long long>* t_current_excluded_ms;
        };

        private:

        // Server used to own this connection directly (a plain
        // `Storage::Database` data member) -- that member is gone. Ownership moved into write_queue_
        // below: the writer thread owns the one general-purpose write
        // connection, and there is no longer any write-capable
        // Storage::Database member on Server itself for a handler to reach
        // for and bypass the queue with (there is nothing to hand it). `db()` just below is the read
        // path's own accessor onto write_queue_'s owned connection
        // ("`db` stays the right handle for R methods, which never go
        // through the queue" -- true before and still true
        // after; a later, separate step is what eventually
        // moves reads onto their own read-only connection pool, not this
        // one). Not const-qualified for the same reason ToolDeps::db isn't:
        // a discipline boundary (R call sites only), not a compiler-
        // enforced one.
        [[nodiscard]] Storage::Database& db()
        {
            return write_queue_->database();
        }

        // A SECOND connection to the
        // exact same on-disk file db() was opened against, dedicated to
        // /v1/ingest/*'s own synchronous handler bodies (negotiate/blob/
        // commit — see handle_ingest_blob's own comment for why the
        // background RemoteIngestJob worker those enqueue is untouched
        // and out of scope). Opened the same way PeriodicBackup.cpp's
        // online_backup already opens its own second connection to this
        // same file (Database::create + its own PRAGMA busy_timeout,
        // never routed through ensure_schema — migrations/schema DDL run
        // exactly once, against db(), at startup) — that's the existing,
        // already-shipped precedent this follows, not a new pattern.
        //
        // WHY A SEPARATE CONNECTION IS SAFE HERE: journal_mode=WAL (set
        // on db() at startup, Schema.cpp) is a property of the DATABASE
        // FILE, not the connection — every connection opened against this
        // file afterward, including this one, automatically operates in
        // WAL mode with no PRAGMA needed to re-enable it. WAL's whole
        // design point is concurrent access: any number of readers run
        // against a stable snapshot without blocking a writer, and up to
        // one writer at a time is admitted at the SQLite level regardless
        // of which connection asked, arbitrated by SQLite's own internal
        // locking — never by application code. So a write ATTEMPTED from
        // this connection while db() (elsewhere, under dispatch_mutex_) is
        // also mid-write is not a correctness hazard: SQLite serializes
        // the two at the file level exactly as it always does for any two
        // writers, whether they're two connections in one process (here)
        // or two separate processes (the problem this file's own
        // busy_timeout/retry_on_busy machinery already exists for). The
        // one real cost is SQLITE_BUSY becoming reachable on this
        // connection's own writes under real contention where it wasn't
        // before (db()'s writes never see it — dispatch_mutex_ already
        // guarantees db() has exactly one writer at a time) — handled by
        // this connection's own busy_timeout PLUS handle_ingest_blob's
        // own Storage::retry_on_busy wrap around its one write
        // (Storage::store_blob), not by taking dispatch_mutex_, which
        // would defeat the entire point: a 32 MB blob write is exactly
        // the kind of slow-I/O already moved OUT from under that
        // lock elsewhere, and putting a NEW slow write under it here
        // would be widening it in the wrong direction, not the bounded
        // "one cheap SELECT" widening authenticate_bearer's own comment
        // (HttpServer.cpp) argues for.
        //
        // nullopt for ":memory:" databases (test-only — no real
        // deployment ever runs against ":memory:", see database_path_'s
        // own comment) — a second ":memory:" connection is a COMPLETELY
        // SEPARATE, empty private database, not a second handle onto the
        // same data (server_test.cpp's own "index: stdio auto-creates…"
        // test already documents this exact SQLite behavior as the
        // reason ITS OWN assertions go through the tool layer instead of
        // a second connection). Also nullopt if Database::create()
        // genuinely fails to reopen the same file Server::create() just
        // opened successfully as db() (logged, not fatal — vanishingly
        // unlikely, e.g. a permissions change mid-startup). Both cases
        // fall back identically: HttpServer.cpp's ingest route handlers
        // check has_value() and, when false, take dispatch_mutex_ around
        // db() for the call instead — the ORIGINAL, always-correct-if-
        // slower fallback, not a silent gap.
        std::optional<Storage::Database> ingest_db_;

        // The read connections the
        // GET /api/work/* routes (serve_work_board, ApiRoutes.cpp) read from,
        // so a whole-board read never occupies the writer thread. Created in
        // Server::create after ensure_schema; opens its connections lazily on
        // the first board read (a nested stdio process never opens one).
        // ~Server closes it -- waiting for any read still in flight -- BEFORE
        // write_queue_->stop_and_drain() and the writer's close_now().
        // SnapshotReader.hpp has the snapshot / replacement / fallback rules.
        std::unique_ptr<Storage::SnapshotReader> snapshot_reader_;

        // Every W/RW-hybrid Storage call site routes through this, and it
        // OWNS the one general-purpose write connection and runs a real
        // std::jthread (WriteQueue.hpp) -- see that header for the full
        // submit()/post()/stop_and_drain() shape.
        //
        // Constructed EAGERLY, in Server's own constructor init list
        // (Server.cpp) -- unlike the lazy ensure_write_queue_started()
        // pattern this replaces. That laziness existed for exactly one
        // reason, now moot: the earlier WriteQueue held a REFERENCE to the old
        // `db_` data member (a Server subobject), and binding that reference inside Server's own
        // constructor — before Server::create()'s `Server server(...)`
        // local is itself move-constructed into the returned
        // std::expected<Server, Error> — would have bound to THIS
        // constructor call's own subobject address, dangling the instant
        // that move happened. The current WriteQueue OWNS its Database BY
        // VALUE instead (moved in), and write_queue_ itself is a
        // unique_ptr<WriteQueue> — a heap allocation whose address never
        // moves when Server moves, only the pointer to it does (same
        // heap-stable-pointee reasoning ingest_queue_/directory_queue_
        // already rely on, this same file, above). So eager construction,
        // right next to ingest_worker_thread_/directory_worker_thread_
        // starting in Server::Server(), is both safe and the natural match
        // for "start the writer thread" — there is no
        // longer a "first real use" to defer to.
        std::unique_ptr<Storage::WriteQueue> write_queue_;

        // The swap-safe embedding provider (see
        // EmbeddingProviderHolder's own comment, top of this file). Its
        // snapshot holds no provider unless the `embeddings` role default or
        // KAARNE_EMBEDDING_BASE_URL/_MODEL/_DIMENSIONS resolve to a valid
        // config — embeddings stay fully optional (Storage Layer plan,
        // Decision E). unique_ptr: heap-stable across Server's move (tool_deps
        // lambdas and query workers hold the raw holder pointer), and the
        // holder's mutex makes it immovable anyway. Declared before every
        // worker thread/queue below, so it is destroyed after them; its own
        // destructor joins any query-embed worker still running.
        std::unique_ptr<EmbeddingProviderHolder> embedding_holder_;

#ifdef KAARNE_ENABLE_THREADING
        // One pool for the whole server's lifetime, shared by every embed
        // dispatch — interactive single-file `index` calls enqueue at High
        // priority, a background `index_directory` job's batches enqueue at
        // Low, so a foreground request never waits behind a large queued
        // backlog (see Storage::embed_symbols). Constructed in create(),
        // started immediately; stopped implicitly by its own destructor.
        std::unique_ptr<Threadix::Threadpool> embedding_pool_;
#endif

        // In-memory only (see TaskRegistry.hpp) — progress for background
        // jobs started by index_directory, polled by task_status. Held via
        // unique_ptr (not by value) specifically so Server stays movable:
        // TaskRegistry holds a std::mutex, which has no move constructor at
        // all, and unique_ptr's own move is a pointer swap regardless of
        // what it points to.
        std::unique_ptr<Tasks::TaskRegistry> task_registry_;

        // In-memory only, same reasoning as task_registry_ (a std::mutex
        // member forces unique_ptr for movability) — the ingest
        // negotiate/blob/commit session state.
        std::unique_ptr<Sessions::IngestSessionRegistry> session_registry_;

        // In-memory only — the runner's own live
        // AgentProcess sessions, looked up by session_id from the SSE
        // relay route (register_api_routes, ApiRoutes.cpp) so an open
        // browser tab can drain + persist a session's raw stdout and tail
        // it live. Same unique_ptr-for-movability reasoning as
        // task_registry_/session_registry_ above (AgentSessionRegistry
        // holds a std::mutex).
        std::unique_ptr<Orchestrator::AgentSessionRegistry> agent_session_registry_;

#if KAARNE_ENABLE_DEBUG_TOOLS
        // The `debug` tool's
        // per-session overrides, in memory only (Tools/ToolsDebug.hpp), handed
        // to every handler as ToolDeps::debug_overrides. A spawned session's
        // calls are all served by its own nested kaarne.exe, so this store
        // lives exactly as long as that session's process: it is never
        // persisted and is gone when the session ends. Compiled out of a
        // release build (KAARNE_ENABLE_DEBUG_TOOLS=OFF).
        std::unique_ptr<Tools::Debug::OverrideStore> debug_overrides_;
#endif

        // session_id -> the worktree
        // it was launched into, when the launch route's `useWorktree` was
        // requested. Deliberately tracked HERE, not as a new field on
        // AgentSessionRegistry's own Session struct: that registry is a
        // pure process-tracking layer or, if a session never used a
        // worktree at all, this map simply has no entry for it. Read/
        // written only from inside authed() API handlers (ApiRoutes.cpp),
        // which already hold dispatch_mutex_ below for the whole handler
        // body — no dedicated mutex needed for the same reason none of
        // this file's other authed()-only state has one.
        std::unordered_map<std::string, Orchestrator::WorktreeInfo> worktree_sessions_;
        // repo_root each entry in worktree_sessions_ was created against
        // — remove_worktree needs it (git worktree remove/prune both run
        // relative to the MAIN checkout, not the worktree being removed),
        // and WorktreeInfo itself deliberately carries no back-reference
        // to it (see Worktree.hpp — it only describes the worktree, not
        // its origin repo).
        std::unordered_map<std::string, std::filesystem::path> worktree_session_repo_roots_;

        // When each tracked worktree
        // was created — the "age" half of "changed worktrees
        // are listed with their disk cost and age." A fourth map (not a
        // field folded into WorktreeInfo itself) for the same reason
        // worktree_session_repo_roots_ is separate: WorktreeInfo
        // (Worktree.hpp) describes the worktree the create/remove/list
        // primitives operate on, not orchestrator-specific bookkeeping
        // about it. steady_clock: only ever compared to "now" from
        // within this same process's lifetime (an age, never persisted
        // or compared across a restart), same reasoning as start_time_
        // below.
        std::unordered_map<std::string, std::chrono::steady_clock::time_point> worktree_created_at_;

        // Plan (Session resume) — a per-session NDJSON line
        // buffer for the SSE relay's own init-event scan, same
        // split-across-chunks hazard the transcript pane's client-side
        // ingest() already handles: a raw stdout chunk drained by
        // process->read_output() can end mid-line, so the scan for
        // `"type":"system","subtype":"init"` needs to hold a fragment
        // until its other half arrives, not just grep the chunk in
        // isolation. Erased once the session's external_session_id is
        // captured (session_ids_pending_capture_ below flips to false and
        // the buffer serves no further purpose) or the session exits.
        std::unordered_map<std::string, std::string> external_session_id_scan_buf_;
        // Sessions still worth scanning — erased on capture (success OR a
        // session that closed with no init event ever seen, e.g. the
        // --verbose-missing failure mode this session's own live testing
        // hit) so a long-running session's drain loop stops paying the
        // scan cost once there's nothing left to find.
        std::unordered_set<std::string> external_session_id_pending_capture_;

        // Session ids
        // THIS process's own agent_session_registry_ has, at some point,
        // held a live AgentProcess for (populated at every local
        // start()/restart() call site: the launch route, /resume, and
        // /interrupt's own auto-respawn, all in ApiRoutes.cpp). Consulted
        // by the SSE content-provider's own `process == nullptr` branch to
        // tell the original case ("an orchestrator-launched
        // session that lives in a different OS process's registry — an
        // absent entry here is a PERMANENT fact this process has no basis
        // to contradict, so defer to the persisted row forever") apart
        // from a second one: a session THIS
        // registry once held live, then lost to a reap this SSE tick never
        // witnessed itself (the background transcript-drain thread's own
        // Tools::drain_and_reap_sessions pass, or a concurrent SSE
        // connection's own close-path) — there, the row's stale "running"
        // is not honest and must not be trusted forever (nothing would
        // ever flip it, hanging that connection open indefinitely). Erased
        // alongside external_session_id_pending_capture_/_scan_buf_ at
        // every place this session is explicitly declared done (the SSE
        // close path's own "exited" write, and the delete route) so this
        // set does not grow unbounded over a long-running server's life.
        std::unordered_set<std::string> locally_spawned_session_ids_;

        // Session ids a route is DELIBERATELY replacing the live process
        // for right now (POST .../resume: kill -> wait_for_exit -> erase ->
        // restart, all under the SAME session_id, with dispatch_mutex_
        // released for most of it). Counted, not a plain set, so two
        // overlapping resumes on one id can't clear each other's mark.
        // While an id is present, the SSE route (ApiRoutes.cpp) must not
        // read "no live process"/"process not Running" as lost or exited —
        // no kaarne_relay_gap marker, no status="exited" write, no
        // ": session-closed" (which the client treats as final and stops
        // reconnecting on) — it keeps the connection open and drains the
        // respawned process once restart() inserts it. Guarded by
        // dispatch_mutex_, same as locally_spawned_session_ids_ above
        // (read by the SSE route under its own db_lock); only ever MUTATED
        // through RespawnInFlightMark (ApiRoutes.cpp — now set by BOTH
        // /resume and POST .../interrupt's own
        // ConsoleHelper-path auto-respawn dance — the SSE checks key off
        // session_id alone, never the specific route that set the mark).
        //
        // ALSO consulted by the background
        // transcript-drain thread's own natural-exit reap hook
        // (Server::run_transcript_drain, Server.cpp): that thread's
        // interval (~2s) is close enough to /resume's own wait_for_exit
        // window that a tick can independently observe this session's
        // killed-but-about-to-respawn process as genuinely Exited and call
        // try_cleanup_worktree on it — deleting the very worktree/build
        // dir the in-flight restart() is about to spawn back into. A
        // session id present here must not be passed to try_cleanup_
        // worktree from that reap hook, same "deliberate respawn in
        // flight, not a lost/exited session" reasoning as the SSE gap-
        // check just above, checked under the SAME dispatch_mutex_ hold.
        std::unordered_map<std::string, int> respawn_in_flight_session_ids_;

        // THE database serialization lock: transactions are per-CONNECTION
        // state, so no two threads may ever interleave work on db()'s one
        // connection. Held by: every dispatch() (tool calls, stdio and
        // /mcp), every /api route (the authed() wrapper — the API routes
        // are writers too), and the two job
        // workers at per-file/per-phase granularity (via
        // DirectoryIndexJob/RemoteIngestJob.db_mutex). The ingest
        // negotiate/blob routes stay outside it on their original
        // reasoning (single-statement, idempotent, no transactions).
        // Wrapped in unique_ptr for the same movability reason as the
        // members above. DECLARED BEFORE the queues/workers below on
        // purpose: reverse destruction order joins both workers before
        // this mutex dies — a worker locking a destroyed mutex is an
        // instant debug-CRT abort (the FIFO regression test catches this).
        std::unique_ptr<std::mutex> dispatch_mutex_;

        // The current dispatch_mutex_ holder,
        // published by whichever ScopedMutexHoldTimer currently holds the
        // mutex (its constructor's own holder_slot_->begin() call) and
        // read by the hang watchdog thread (run_hang_watchdog, below)
        // WITHOUT ever taking dispatch_mutex_ itself. unique_ptr-wrapped
        // for the same movability reason as dispatch_mutex_ just above:
        // Storage::ActivityMarker owns a std::mutex, which has no move
        // constructor, and Server itself stays movable (Server(Server&&) is
        // defaulted) — a plain value member here would make that defaulted
        // move ill-formed. Heap-stable from construction, so it's safe to
        // hand hang_watchdog_thread_ a raw pointer to it at construction
        // time even though `this` itself moves right after (Server::
        // create() returns Server by value) — same reasoning ingest_queue_.
        // get()/directory_queue_.get() already give their own worker
        // threads.
        //
        // NOTE: this is a SEPARATE, already-correct mechanism from the
        // excluded_ms accumulator below ScopedMutexHoldTimer now owns
        // per-instance (Server.hpp, ScopedMutexHoldTimer's own comment)
        // — dispatch_holder_ answers "who holds the mutex
        // right now, since when" for the hang watchdog's STILL-HELD check;
        // it has nothing to do with excluded/held-time accounting and is
        // untouched by that task.
        std::unique_ptr<Storage::ActivityMarker> dispatch_holder_ = std::make_unique<Storage::ActivityMarker>();

        // The ApiRoutes.cpp call sites' own shorthand for
        // constructing an UnlockForSlowIo bound to THIS Server's own
        // dispatch_mutex_, without every one of them repeating the same
        // three-line lambda. Safe to call from ANY authed()/runner_authed()-
        // wrapped route body (the only place this private method is
        // reachable from) because that wrapper's own ScopedMutexHoldTimer
        // already holds dispatch_mutex_ for the whole handler. Tool
        // handlers (ToolDeps-based, a different TU) use deps.
        // dispatch_mutex_held_by_caller/note_dispatch_unlocked_ms instead —
        // see Server::handle_tools_call's own wiring and ToolDeps::
        // dispatch_mutex_held_by_caller's own comment for why that field,
        // unlike this method, can't just reuse db_mutex.
        //
        // The note callback now forwards straight to
        // ScopedMutexHoldTimer::note_unlocked_ms — a static, thread_local-
        // routed call, not a Server-owned accumulator — so this lambda no
        // longer captures `this` for that purpose (still passes
        // dispatch_mutex_.get()/dispatch_holder_.get() by value from the
        // enclosing method, which is why the method itself is still a
        // Server member).
        //
        // `site` defaults to the CALLER's own
        // file:line (CallSiteLabel's source_location default is evaluated
        // at this method's call site) and is forwarded, so the slow-io
        // span UnlockForSlowIo opens names the route line, not this one.
        [[nodiscard]] UnlockForSlowIo unlock_dispatch_for_slow_io(Storage::CallSiteLabel site = {})
        {
            return UnlockForSlowIo(
                dispatch_mutex_.get(),
                [](std::chrono::milliseconds ms) { ScopedMutexHoldTimer::note_unlocked_ms(ms); }, dispatch_holder_.get(),
                std::move(site));
        }

        // Directory jobs must not each get a free-running jthread: they
        // would all share db()'s single connection, and two overlapping
        // jobs would interleave BEGIN/COMMIT on it — every file would fail
        // with "cannot start a transaction within a transaction", and
        // worse, one thread's COMMIT could commit another thread's
        // half-written transaction (a real corruption vector). The rule:
        // everything DB-touching runs SEQUENTIALLY; parallelism stays only
        // in CPU-bound stages. Same FIFO shape as ingest_queue_ below —
        // one worker, jobs run to completion in submission order; WITHIN a
        // job the db mutex is taken per file (DirectoryIndexJob.db_mutex),
        // so a minutes-long bulk index interleaves with tool calls at file
        // granularity instead of starving them. Job-level parallelism was
        // only ever plausible for a first-index of a huge repo; steady
        // state is auto-repair-style trickle.
        //
        // A queued job's raw `provider` pointer is backed by the
        // keep-alive stored NEXT TO it (the snapshot the enqueuing call took),
        // held by the worker until run_directory_index returns — so a
        // provider swap while the job waits or runs never frees it.
        struct QueuedDirectoryJob
        {
            Indexing::DirectoryIndexJob job;
            std::shared_ptr<const Embedding::Provider> provider_keepalive;
        };
        struct DirectoryQueueState
        {
            std::mutex mutex;
            std::condition_variable_any cv;
            std::deque<QueuedDirectoryJob> jobs;
            std::function<void(std::string_view)> fault_hook; // set_background_fault_hook_for_test's "directory-index" site
        };
        std::unique_ptr<DirectoryQueueState> directory_queue_;

        // One dedicated ingest worker thread
        // (FIFO), not a second free-running writer — negotiate/blob
        // routes touch only session state and the content-addressed
        // `blob` table (safe, idempotent, no dispatch lock needed) and
        // stay concurrent; commit is what actually writes symbol/file
        // state, so it's enqueued here instead of running on whichever
        // httplib worker thread received the request. (A fixed roster of
        // writers would rot: the /api routes and directory jobs are writers
        // too. Every writer serializes behind dispatch_mutex_; see
        // its comment for the full roster.) Mutex+condition_variable_any
        // (not a plain condition_variable — needs the std::stop_token-
        // aware wait overload) wrapped in unique_ptr for the same
        // movability reason as the members above.
        // Same keep-alive-next-to-the-job shape as
        // QueuedDirectoryJob above.
        struct QueuedIngestJob
        {
            Indexing::RemoteIngestJob job;
            std::shared_ptr<const Embedding::Provider> provider_keepalive;
        };
        struct IngestQueueState
        {
            std::mutex mutex;
            std::condition_variable_any cv;
            std::deque<QueuedIngestJob> jobs;
        };
        std::unique_ptr<IngestQueueState> ingest_queue_;

        // The defect: GET /api/repos/:id's own truncated-scan
        // branch (ApiRoutes.cpp, just below cached_build_profile's miss
        // path) used to fire the FULL 30s-budget resolve_build_profile_
        // bounded call — the filesystem walk itself — INSIDE a write_
        // queue().post() lambda, i.e. ON WriteQueue's single writer thread
        // (WriteQueue.cpp run(), job.fn(db_)). That blocked every OTHER
        // DB write in the whole daemon for up to 30s per truncated repo,
        // and with no dedupe a cache-miss storm (N concurrent truncated
        // requests for the SAME repo) serialized N x 30s on that one
        // thread. This queue moves the scan OFF the writer entirely: its
        // one worker (build_profile_refresh_thread_, below) runs the scan
        // itself here, then hands only the cheap cache_build_profile
        // write to write_queue().post() — same "never a second, drifting
        // implementation" reasoning DirectoryQueueState/IngestQueueState
        // above already establish (same FIFO mutex+condition_variable_any
        // +deque shape), kept as a THIRD, separate queue rather than
        // folded into either: this is Server.hpp's own subsystem per the
        // fix-up's "Server.{hpp,cpp} owns the refresher" instruction,
        // ApiRoutes.cpp has no standing to add a Server member of its own,
        // and Indexing's two queues above are a different subsystem
        // (directory/remote-ingest jobs, not build-profile detection).
        //
        // `inFlight` is the dedupe: request_build_profile_refresh() below
        // (same mutex, no separate lock needed) skips enqueuing a second
        // job for a repo id already queued or currently running — a
        // cache-miss storm now schedules exactly one refresh per repo, not
        // one per truncated request.
        struct BuildProfileRefreshJob
        {
            std::filesystem::path repoRoot;
            std::int64_t repoId = 0;
        };
        struct BuildProfileRefreshQueueState
        {
            std::mutex mutex;
            std::condition_variable_any cv;
            std::deque<BuildProfileRefreshJob> jobs;
            std::unordered_set<std::int64_t> inFlight;
        };
        std::unique_ptr<BuildProfileRefreshQueueState> build_profile_refresh_queue_ = std::make_unique<BuildProfileRefreshQueueState>();

        // The three workers, LAST on purpose: reverse destruction order
        // joins them (drains queued jobs; request_cancel_all in ~Server
        // makes a running job wind down file-granularly first) before
        // their queues, the db mutex, db(), or task_registry_ are torn
        // down. All three started in the constructor, immediately idle-
        // waiting — safe before Server reaches its final address because
        // each thread body only ever touches its heap-stable QueueState
        // (and, for build_profile_refresh_thread_, write_queue_.get() --
        // heap-stable for the same reason transcript_drain_thread_'s own
        // comment gives, see its Server.cpp definition) until a job is
        // actually popped, and jobs are only pushed at real call time,
        // well after construction completes. build_profile_refresh_
        // thread_ is declared AFTER write_queue_ (well above) so reverse
        // destruction joins it BEFORE write_queue_ is stopped/drained --
        // ~Server() also does this explicitly, belt-and-braces (see its
        // own comment) rather than relying on declaration order alone.
        std::jthread directory_worker_thread_;
        std::jthread ingest_worker_thread_;
        std::jthread build_profile_refresh_thread_;

        // The automatic-backup job (protects the index against a bug
        // wiping part of it while only a stale manual backup exists): started at the end of
        // create() once database_path_ is known — NOT in the constructor,
        // where it isn't set yet — and left default-constructed (not
        // joinable, never runs) when database_path_ is ":memory:", since
        // there's no real file to protect and a second ":memory:"
        // connection would just be an unrelated empty database. Unlike
        // directory_worker_thread_/ingest_worker_thread_ above, this thread
        // never touches db(), dispatch_mutex_, or any other Server member —
        // Storage::run_periodic_backup opens its own independent
        // connection onto the database file (Storage/PeriodicBackup.hpp's
        // own top comment explains why: touching the shared connection
        // under dispatch_mutex_ would stall every in-flight tool call/route
        // for the whole backup, which this feature must not do). That also
        // means declaration order relative to db() carries no lifetime
        // hazard here — placed with the other two background threads
        // purely for readability. std::jthread's own destructor requests
        // a stop and joins, so no explicit shutdown code is needed in
        // ~Server(); Storage::run_periodic_backup's interruptible sleep
        // (condition_variable_any + stop_token, same primitive the queues
        // above use) wakes immediately instead of blocking exit for up to
        // a full Storage::kBackupInterval.
        // The live backup schedule -- timer
        // + "Back up now" + last result -- shared by backup_thread_ and the
        // /api/storage/backup routes. Heap-allocated (Server is movable) and
        // declared BEFORE backup_thread_ so it outlives that thread. Its
        // mutex is a leaf: nothing under it calls out.
        std::unique_ptr<Storage::BackupScheduler> backup_scheduler_;
        // The sqlite file the built-in copy reads; "" for a server backend
        // (its scheduler is command-only and never copies).
        std::string backup_database_path_;
        // What the backup settings
        // resolve against (resolve_server_backup_settings). anchor: the sqlite
        // file, or for a server backend the instance root's database path
        // (resolve_database_path_from_env, the provider-secrets store's own
        // precedence), so its default dir is <instance dir>/backups, never the
        // cwd. server_backend: the live backend name, "" when file-backed.
        // Both "" for a ":memory:" sqlite Server (no scheduler).
        std::string backup_settings_anchor_;
        std::string backup_server_backend_;
        std::jthread backup_thread_;

        // build_census_state_
        // MUST be declared here, before worktree_reap_thread_ and
        // build_census_thread_ just below, not down in the "caching"
        // section (that's where BuildCensusState's
        // own full rationale is — see current_build_census()'s
        // comment there for what this is FOR; this comment is only about
        // WHERE it lives and why). Members are destroyed in REVERSE
        // declaration order, and both threads below hold a raw
        // BuildCensusState* into this object the whole time they run
        // (run_periodic_worktree_reap's own build-budget-eviction
        // step, and every tick of run_periodic_build_census_refresh) —
        // there is no lock around the POINTER itself, only around
        // state->mutex once it's already been dereferenced. With the
        // state declared AFTER the threads (the old, buggy order),
        // ~Server()'s implicit member teardown freed this object — and
        // its mutex — before either jthread's own destructor got a chance
        // to request_stop()/join(), so a tick already past its stop_token
        // check (see run_periodic_build_census_refresh's own comment)
        // could go on to dereference an already-freed `state`: a
        // shutdown-time use-after-free, probability proportional to
        // 1/census-interval. Declared here instead, reverse destruction
        // order joins BOTH threads (below) well before this object is
        // torn down — same heap-stable-pointee-outlives-its-threads
        // discipline as directory_queue_/ingest_queue_ above the two
        // queue workers just above. Belt and braces: ~Server() ALSO
        // explicitly request_stop()s/join()s both threads now (see its
        // own comment), rather than relying on declaration order alone.
        struct BuildCensusState
        {
            std::mutex mutex;
            std::optional<Orchestrator::PersistedBuildCensus> census;
            // The database whose backups dir the
            // folder census covers. Set once in create(), before the thread
            // starts; read only by that thread.
            std::string database_path;
            // BUDGET + FREE-SPACE FLOOR: breach / recovery of the free-space floor,
            // observed by the census refresher every tick and by the reclaim tick (under `mutex`), and the
            // reap thread's scheduler the refresher asks for a reclaim tick at once on a breach (set once in
            // create(), before either thread starts; null = no reap thread in this process).
            Orchestrator::FreeSpaceFloorMonitor floor_monitor;
            ReapScheduler* reclaim_trigger = nullptr;
            std::optional<std::chrono::steady_clock::time_point> last_reclaim_request;
        };
        std::unique_ptr<BuildCensusState> build_census_state_ = std::make_unique<BuildCensusState>();

        // worktree_reap_thread_'s live
        // schedule (see ReapScheduler above). Declared here, BEFORE the
        // thread, for the exact reason build_census_state_ is: the thread
        // holds a raw pointer into it, so reverse destruction order (and
        // ~Server()'s explicit join) must finish the thread first. Created
        // in create() for every Server (the PUT route notifies it whether
        // or not this process runs the reap thread); null only for a
        // Server that never went through create().
        std::unique_ptr<ReapScheduler> reap_scheduler_;
        // worktree_reap_thread_'s run log
        // (WriteQueueReapRunSink over write_queue_, which is declared above
        // and outlives it). Declared before worktree_reap_thread_ for the
        // same lifetime reason as reap_scheduler_.
        std::unique_ptr<ReapRunSink> reap_run_sink_;
        // The runner of phased jobs (the job table's 'runner' rows). Created in
        // create() for every Server; its hooks hold only heap-stable pointers (write_queue_, task_registry_) and
        // values, never `this`, so the Server stays movable. Declared after write_queue_ and task_registry_, and
        // reset explicitly in ~Server() before write_queue_ drains: a job stopped by the shutdown records
        // 'interrupted' through the queue on its way out.
        std::unique_ptr<Storage::JobRunner> job_runner_;

        // A daily pass in the
        // dashboard process — same shape, same gating, and the exact
        // same lifetime reasoning as backup_thread_ just above: started
        // at the end of create() once database_path_ is known, left
        // default-constructed (not joinable) for ":memory:" or a
        // non-dashboard process, and never touches db()/dispatch_mutex_/
        // any other Server member of its own — Server::run_periodic_
        // worktree_reap (Server.cpp) opens its own independent DB
        // connection per tick, same "never stall an in-flight request"
        // reasoning PeriodicBackup.hpp's own top comment gives for
        // backup_thread_. Unlike backup_thread_,
        // this one is now ALSO explicitly request_stop()'d/join()'d in
        // ~Server() (see its own comment) — it holds a raw pointer into
        // build_census_state_ just above, so leaving it to its own
        // jthread destructor (which only runs during this class's
        // implicit member teardown, AFTER the destructor body has
        // returned) would be relying on declaration order alone for the
        // UAF fix; belt and braces instead, same posture as directory_
        // worker_thread_/ingest_worker_thread_/transcript_drain_thread_.
        std::jthread worktree_reap_thread_;

        // Same shape, gating (real
        // database file AND is_dashboard_process — see worktree_reap_
        // thread_'s own comment above; this thread doesn't actually need a
        // DB connection at all, run_periodic_build_census_refresh opens
        // none, but it's gated identically anyway so the test suite's many
        // ":memory:"/non-dashboard Server::create() calls don't each spin
        // up one more real OS thread that never does anything but sleep-
        // and-exit) and lifetime reasoning as worktree_reap_thread_.
        // build_census_state_ is heap-stable (unique_ptr, declared just
        // above, before this thread — see ITS comment for why the order
        // matters) so passing its raw pointer into this thread at
        // construction is safe despite Server itself being moved right
        // after (same reasoning ingest_queue_.get()/directory_queue_.get()
        // give for the two worker threads). It is
        // explicitly request_stop()'d/join()'d in ~Server() too, same
        // belt-and-braces reasoning as worktree_reap_thread_'s own comment
        // just above — no longer left to this jthread's own destructor.
        std::jthread build_census_thread_;

        // The background transcript drain thread (see
        // run_transcript_drain's own comment above for the full design).
        // Declared here (after dispatch_mutex_, db(), agent_session_registry_
        // — all declared well above) so reverse destruction order joins
        // this thread (request_stop, per std::jthread's own destructor)
        // BEFORE any of those are torn down; same placement reasoning as
        // directory_worker_thread_/ingest_worker_thread_/backup_thread_
        // right above. Started lazily (ensure_transcript_drain_started(),
        // not the constructor or create()) — see that method's own
        // comment for why construction time is too early for this one.
        std::jthread transcript_drain_thread_;
        bool transcript_drain_started_ = false;

        // The remote vector store's
        // outbox pump (Storage::run_remote_vector_sync). Holds write_queue_.get()
        // (heap-stable, declared well above) and touches no db()/dispatch_mutex_
        // or AgentSessionRegistry: a WriteQueue job collects, the HTTP send runs
        // with no lock, a second job acks. Started in create() with the same gate
        // as worktree_reap_thread_ (the dashboard process, a real database file);
        // idle while vector_store is not remote. Joined in ~Server() before
        // write_queue_->stop_and_drain(), like build_profile_refresh_thread_.
        std::jthread remote_vector_sync_thread_;

        static void run_directory_worker(std::stop_token stop_token, DirectoryQueueState* queue);
        static void run_ingest_worker(std::stop_token stop_token, IngestQueueState* queue);
        void enqueue_ingest_job(Indexing::RemoteIngestJob job, std::shared_ptr<const Embedding::Provider> provider_keepalive);

        // build_profile_refresh_
        // thread_'s own body. Static, captures no `this` (same reasoning
        // as run_directory_worker/run_ingest_worker just above — handed to
        // std::jthread inside Server::Server(), before the constructor
        // returns and Server::create()'s own `return server;` moves the
        // object again). `queue` is build_profile_refresh_queue_.get()
        // (heap-stable, unique_ptr); `write_queue` is write_queue_.get() —
        // the SAME heap-stable-raw-pointer contract hang_watchdog_thread_'s
        // own body already relies on for this exact member (see its
        // Server.cpp definition's comment). Pops one job at a time
        // (strictly FIFO, same wait/pop shape as run_directory_worker/
        // run_ingest_worker), runs Build::resolve_build_profile_bounded
        // ITSELF — off the writer thread, off dispatch_mutex_, on this
        // dedicated worker — then posts only the cheap Build::
        // cache_build_profile write. Clears the job's repo id from
        // `queue->inFlight` once done, so a later truncated request for
        // the SAME repo can schedule another refresh.
        static void run_build_profile_refresh_worker(
            std::stop_token stop_token, BuildProfileRefreshQueueState* queue, Storage::WriteQueue* write_queue);

        // ApiRoutes.cpp's GET
        // /api/repos/:id route calls this (via `this`, same member-
        // function-of-Server access every other route handler already
        // has) instead of firing its own write_queue().post() job, per
        // this fix-up's own "Server.{hpp,cpp} owns the refresher"
        // instruction. Dedupe lives here: a repo id already present in
        // build_profile_refresh_queue_->inFlight is left alone (a refresh
        // for it is already queued or running) — this is the ONE thing
        // that turns a cache-miss storm into exactly one refresh per repo
        // instead of one per truncated request.
        void request_build_profile_refresh(std::filesystem::path repo_root, std::int64_t repo_id);

        // worktree_reap_thread_'s own body.
        // Static, and DELIBERATELY captures no `this` (same reasoning
        // backup_thread_'s own comment gives, applied literally): this
        // function is handed to std::jthread inside Server::create(),
        // before create()'s `return server;` moves the constructed Server
        // out to its caller — a captured `this` at that point would point
        // at the pre-move local about to be invalidated. `database_path`
        // and `interval` are passed by value at construction time instead
        // (same convention Storage::run_periodic_backup's own free-
        // function signature already uses for the identical reason).
        // write_lifecycle_log is itself `static` (no `this` of its own —
        // see its own declaration above), so this calls it directly
        // rather than duplicating its fopen(".kaarne/server.log") body.
        // Sleeps FIRST (same reasoning as Storage::run_periodic_backup's
        // own doc comment: a short-lived test server is destroyed well
        // within one interval, so its stop_token fires during the
        // initial wait and the thread exits having never touched disk).
        // A fresh DB connection is opened PER TICK (never db()/
        // dispatch_mutex_) so a slow reap pass never stalls an in-flight
        // request. A failed tick is logged and swallowed — one bad cycle
        // must not kill the thread, the next interval tries again.
        //
        // `census_state` is build_census_state_.get(), same heap-stable-
        // pointer reasoning as everywhere else it's handed to a thread:
        // this function's own build-budget-eviction step reads
        // whatever build_census_thread_'s own refresher last wrote there
        // (a mutex-lock-and-copy, no filesystem IO) and hands it to
        // Orchestrator::run_build_budget_tick as its new `persisted_census`
        // argument — see that function's own Worktree.hpp comment for the
        // "reap READS the persisted census, never walks" contract this
        // satisfies. `BuildCensusState` is already fully defined above
        // (declared before worktree_reap_thread_ — see that struct's own
        // comment for why the order
        // matters), so no forward declaration is needed here.
        //
        // The fixed `interval` parameter
        // (kWorktreeReapInterval, 24 h) is replaced by `scheduler` (reap_
        // scheduler_.get(), same heap-stable-pointer reasoning): the run
        // interval and both *_after_hours are now read LIVE -- the
        // interval by the scheduler before every wait, the after-hours at
        // every pass, as they always were for the session-age tick.
        // `run_sink` records every run (START +
        // END, see run_recorded_reap_wake); owned by the Server, declared
        // before worktree_reap_thread_ so it outlives the thread.
        static void run_periodic_worktree_reap(
            std::stop_token stop_token, std::string database_path, ReapScheduler* scheduler, BuildCensusState* census_state,
            ReapRunSink* run_sink);

        // build_census_thread_'s own
        // body. Static, captures no `this` (same reasoning as run_
        // periodic_worktree_reap just above — this is handed to std::
        // jthread inside create(), before `return server;` moves the
        // constructed Server out from under it). `state` is build_census_
        // state_.get() — heap-stable (unique_ptr), safe to hand out at
        // construction time for the same reason ingest_queue_.get()/
        // directory_queue_.get() already are. Unlike run_periodic_
        // worktree_reap, this opens NO database connection at all: the
        // guards this refresher checks (a build dir's own lock file,
        // build_root()/.gate-lock's existence) are pure filesystem state,
        // never DB-derived — the ONLY thing here that reads config.json is
        // RootsConfig::resolve_census_interval_seconds/resolve_census_
        // pause_during_gate, re-resolved fresh every loop iteration (not
        // cached once at thread start) so a live Settings change takes
        // effect from the NEXT sleep cycle without a daemon restart.
        // Sleeps FIRST, same reasoning as run_periodic_worktree_reap's own
        // comment: a short-lived test Server is destroyed well within one
        // interval, so its stop_token fires during the initial wait and
        // this thread exits having never touched disk. A tick paused for
        // the gate lock, or one whose census.json write fails, is logged
        // and swallowed (the in-memory copy still updates even on a write
        // failure — see write_build_census_json's own caller comment
        // below) — one bad cycle must not kill the thread.
        static void run_periodic_build_census_refresh(std::stop_token stop_token, BuildCensusState* state);
        // One reclaim listing over census_state's folder
        // census -- log lines + census_state->census->reclaim. Called by run_periodic_worktree_reap's sweep.
        // With a switch on, the rows it reclaims are removed (execute_reclaim_listing: each re-verified right
        // before its delete); `should_stop` ends the removal loop early (the daemon is stopping).
        static void run_reclaim_listing_tick(Storage::Database& db, BuildCensusState* census_state, const std::function<bool()>& should_stop);
        // The refresher's per-tick floor step -- probe, observe the breach/recovery, log a
        // transition, and on a breach (and every kFolderCensusMinInterval while still below) ask
        // census_state->reclaim_trigger for a reclaim tick. Never touches the database. Returns the transition
        // and whether a reclaim tick was asked for.
        static std::pair<Orchestrator::FreeSpaceFloorMonitor::Transition, bool> run_free_space_floor_check(BuildCensusState* census_state);

        // The real continuous background drain: drains every live
        // AgentSessionRegistry entry on a
        // fixed interval, regardless of whether an SSE client or an
        // orchestrator/session tool call happens to be polling that
        // particular session right now. Purely additive: the drain-before-erase discipline (this
        // class's own log_and_persist_drained_output) and the
        // SSE route's own kaarne_relay_gap marker (ApiRoutes.cpp) are both
        // untouched — this only means an otherwise-unwatched session's
        // stdout no longer sits buffered in AgentProcess's own memory
        // until something else happens to drain it. Reuses Tools::
        // drain_and_reap_sessions (ToolsOrchestrator.hpp), which in turn
        // reuses drain_and_persist_session_output's shared core, rather
        // than re-deriving the find/read_output/persist/drain_follow_ups
        // sequence a third time.
        //
        // To bound the dispatch_mutex_ hold time, each tick drains+reaps at most
        // kTranscriptDrainBudgetPerTick sessions rather than the
        // registry's entire, ever-growing list_session_ids() in one
        // unbroken pass — see drain_and_reap_sessions's own header comment
        // for the bounded-hold-time design, and this method's own cursor
        // local for how a capped pass still eventually reaches every
        // session id over enough ticks rather than only ever revisiting
        // the same front slice. "Every live entry" above is still the
        // eventual outcome across ticks, just no longer a single-pass,
        // single-lock-hold guarantee.
        //
        // Static + free-standing pointers, not a member function
        // capturing `this` — same discipline as run_directory_worker/
        // run_ingest_worker/Storage::run_periodic_backup: Server::create()
        // returns a Server by value and this class stays movable
        // (Server(Server&&) is real, not just declared), so nothing this
        // thread touches may be bound to `this` before the object has
        // settled at its final address. Unlike backup_thread_ (which
        // sidesteps the question entirely by opening its own independent
        // connection and never touching db()/dispatch_mutex_ at all), this
        // one needs the live, shared Database& under dispatch_mutex_ —
        // db()'s single connection may never be touched by two threads at
        // once — so it can only start once `this` is guaranteed to never
        // move again. ensure_transcript_drain_started() below is called
        // from run()/run_http(), the first points guaranteed to run from
        // that final, settled address (main.cpp never moves `server`
        // after Server::create() returns; see both callers' own comments).
        //
        // Sleeps for `interval` BEFORE its first pass (same idiom as
        // Storage::run_periodic_backup) — a short-lived test Server,
        // destroyed well within one interval, never actually drains
        // anything.
        //
        // This loop deliberately does NOT
        // run one last pass of its own when stop_token fires (see its own
        // definition, Server.cpp — it just returns) — ~Server() is what
        // owns the actual shutdown-time final drain now, running it AFTER
        // this thread (and the two queue workers below) have already been
        // stopped and joined, so there is exactly one final pass, not a
        // race between this thread's own and the destructor's.
        // Takes
        // `Storage::WriteQueue* write_queue` (not `Storage::Database*`) —
        // the drain this thread performs is a queued job, not a direct db
        // write under dispatch_mutex (Tools::drain_and_reap_sessions' own
        // comment). write_queue_.get() is exactly as safe for this thread
        // to capture as dispatch_mutex_.get() already was, and
        // is heap-stable for this object's whole lifetime (write_queue_
        // is constructed eagerly in Server::Server(), see its own comment).
        // `pending_capture` is a raw pointer into
        // the SAME Server-owned member set try_capture_external_session_id
        // already touches — exactly the same "valid for the rest of the
        // process's life once handed out" reasoning as `dispatch_mutex`/
        // `write_queue`/`registry` above, now extended to this one so this
        // loop can also run capture_pending_external_ids_from_persisted_
        // rows, instead of leaving a session's external_session_id capture
        // entirely dependent on the SSE route getting there first.
        // `self` is the SAME "raw pointer
        // into Server-owned state, valid for the rest of the process's
        // life once ensure_transcript_drain_started() has decided it's
        // safe to hand pointers out" reasoning this whole parameter list
        // already relies on (see the block comment above) — added here
        // rather than left `this`-independent so this loop can call
        // Server::try_cleanup_worktree for whatever session ids this
        // tick's own Tools::drain_and_reap_sessions pass just confirmed
        // Exited (see that call's own comment in the definition below):
        // the natural-exit reap this task exists to add. try_cleanup_
        // worktree's own unlock_dispatch_for_slow_io() unconditionally
        // unlocks-then-relocks dispatch_mutex_, so every call site below
        // still needs it held first, same as any authed() handler.
        static void run_transcript_drain(
            std::stop_token stop_token, std::mutex* dispatch_mutex, Storage::WriteQueue* write_queue,
            Orchestrator::AgentSessionRegistry* registry, std::chrono::milliseconds interval,
            std::unordered_set<std::string>* pending_capture, Server* self);

        // Called from run_transcript_drain, but only every
        // kGitConfigWatchTickStride'th tick (Server.cpp's own comment on
        // that constant) and OUTSIDE run_transcript_drain's own dispatch_
        // mutex_ hold (this function is called before that tick's
        // ScopedMutexHoldTimer scope even opens — see the call site) —
        // this detector's own read (`Storage::list_workspaces`/`list_repos`
        // /`repo_local_root`/`list_agent_sessions_for_workspaces`, the same
        // shape run_periodic_worktree_reap's own inline scan already uses)
        // goes through `write_queue` as an ordinary submitted job, never a
        // direct `db()` touch, and every `git config --list --show-origin`
        // subprocess this pass spawns (Orchestrator::check_git_config_drift,
        // Worktree.hpp) runs on THIS thread with no lock held at all —
        // exactly the "own connection, never dispatch_mutex_" posture this
        // task's own brief asks for, just reached via write_queue's
        // existing single shared connection instead of a second bespoke
        // one (run_periodic_worktree_reap's own 24h cadence is far too
        // slow for this task's 60s detection bar, so this rides run_
        // transcript_drain's 2s-ish loop instead — see that thread's own
        // interval comment). Any resulting AgentNotificationStore row
        // (Storage::create_notification) is likewise a second, small
        // write_queue job — never a raw db() write from this thread.
        // Static + `this`-independent, same reasoning as capture_pending_
        // external_ids_from_persisted_rows just below: only reachable from
        // run_transcript_drain, private is fine between two Server statics.
        static void run_git_config_watch_pass(Storage::WriteQueue& write_queue);

        // Called from run_transcript_drain, once
        // per tick, AFTER Tools::drain_and_reap_sessions (so anything that
        // call just persisted is already visible here too): for every
        // session still in `pending_capture`, re-reads its FULL persisted
        // transcript (Storage::read_transcript_events, since=0 — these
        // sessions are new/short-lived, so a full re-scan each tick is
        // bounded) and scans those rows' bodies for the "system"/"init"
        // line, regardless of which drain path originally persisted them.
        // Deliberately does NOT touch the live process's own pipe (an
        // earlier version of this fix did, via read_output(), and that was
        // a regression — see this static's own definition comment,
        // Server.cpp, for why this version never does that).
        // `this`-independent private static (same "run_transcript_drain
        // never touches `this`" reasoning) so it's callable from that
        // static function too, only reachable by another Server member
        // (private is fine between them).
        static void capture_pending_external_ids_from_persisted_rows(
            Storage::Database& db, Storage::WriteQueue& write_queue, std::unordered_set<std::string>& pending_capture);

        // Idempotent (transcript_drain_started_ guards it) — main.cpp only
        // ever calls one of run()/run_http() on a given Server, but this
        // stays safe to call from both (and safe against a future/test
        // caller invoking either twice on one instance) rather than
        // silently assuming that invariant holds forever.
        void ensure_transcript_drain_started();

        // nullopt means "don't write a response" — true for notifications,
        // per JSON-RPC 2.0. `context` is who's calling — stdio's run() and
        // HTTP's authenticated POST /mcp handler each build their own and
        // pass it straight through to handle_tools_call and
        // every Tool::handler.
        std::optional<Response> dispatch(const Request& request, const CallContext& context);

        [[nodiscard]] static nlohmann::json handle_initialize(const Request& request);
        [[nodiscard]] static nlohmann::json handle_tools_list(const Request& request);

        // Non-static: dispatches to handle_index_tool, which needs db().
        [[nodiscard]] std::expected<nlohmann::json, Error> handle_tools_call(const Request& request, const CallContext& context);

        // The role check, run in handle_tools_call
        // right after the tool is resolved and BEFORE its handler —
        // returns an unexpected Forbidden error (never any other code) on
        // denial, an empty success otherwise. `context.principal ==
        // nullopt` (the operator) always passes — see CallContext.hpp's
        // own reasoning: absence is the honest
        // representation of "the person at the keyboard of the machine
        // that owns the database." With the ToolAction refactor (which
        // retired the min_role_for_arguments lambda): for an
        // action-dispatched tool the matched action's own min_role is the
        // effective requirement, read from `tool.actions` — still generic
        // dispatch policy, never a by-tool-name check. Reads `db` via
        // Storage::highest_role. Static (takes `db`
        // instead of db()) so enforce_tool_call_gates can run it for a
        // re-entered tool too.
        [[nodiscard]] static std::expected<void, Error> enforce_role(
            Storage::Database& db, const Tool& tool, const nlohmann::json& arguments, const CallContext& context);

        // Roles as actual permission gates: agent_profile.allowed_tools_json
        // enforcement, run in handle_tools_call alongside enforce_role
        // above (before it, though order between the two doesn't change the
        // outcome — either can refuse). Unlike enforce_role, this does NOT
        // exempt "no principal" — it keys on own_agent_session_id_ (this
        // whole Server process being a spawned session, KAARNE_AGENT_
        // SESSION_ID) instead of the calling principal, since a spawned
        // session commonly has none over stdio. nullopt own_agent_session_id_
        // (the bare operator) always passes — same exemption pattern
        // enforce_role's own operator check and orchestrator(action=
        // "delete")'s depth-scoped caller check both already give it. Reads
        // db() via Storage::get_agent_session / find_agent_profile_by_name;
        // a session with no role (ad-hoc launch), or a profile with empty/
        // unset allowed_tools_json (today's default for every existing
        // profile), passes unrestricted — additive, never a default
        // lockdown. Per-call refusal, not a hidden tool: MCP tool lists are
        // pinned at connect, so a restricted session
        // still SEES every tool in tools/list — calling one outside its
        // profile's allowedTools just gets a clean Forbidden here instead of
        // dispatching. Static: `db`/`own_agent_session_id`
        // are passed in (handle_tools_call passes db()/own_agent_session_id_)
        // so enforce_tool_call_gates can run it for a re-entered tool too.
        [[nodiscard]] static std::expected<void, Error> enforce_allowed_tools(
            Storage::Database& db, const std::optional<std::string>& own_agent_session_id, const Tool& tool);

        // authorize_repo_target/resolve_repo_argument moved
        // to free functions in Mcp/Tools/RepoTarget.hpp (included above) —
        // they only ever read/wrote db(), nothing Server-specific, and are
        // shared by five tools and two ingest handlers alike now that
        // neither needs Server to exist. Every MCP tool's own handler body
        // moved out too, into src/kaarne/Mcp/Tools/*.cpp — see
        // tool_registry()'s own comment for how they're assembled back
        // into one list (Tools::register_all, CMake-generated).

        // The ingest routes — HTTP-only (no stdio
        // equivalent), called directly from HttpServer.cpp's route
        // handlers (a member function of the same class, not a separate
        // module — no friend declaration needed). Plain REST, not
        // JSON-RPC: errors are kaarne::Error the same as every other
        // handler in this file, mapped to an HTTP status by
        // HttpServer.cpp's own ingest_error_status, not to a JSON-RPC
        // error envelope.
        //
        // `db`: the connection to run this
        // handler's own db() touches against — NOT implicitly db() anymore.
        // These three handlers used to reach for the member db() directly
        // with no lock at all (an invariant gap:
        // negotiate/blob/commit all run synchronously on an arbitrary
        // httplib worker thread, never behind dispatch_mutex_, "by
        // design" per the ingest routes' own original single-statement/
        // idempotent reasoning — true for negotiate's/commit's reads but
        // never actually true for blob's own write). HttpServer.cpp's
        // route handlers now pick which connection to pass: server.
        // ingest_db_ (below) when one exists — a dedicated second
        // connection to the SAME on-disk file, so a large blob write
        // never has to wait behind, or make wait, anything else already
        // mid-flight through dispatch_mutex_ — or, for the one case a
        // second connection can't exist at all (":memory:", test-only —
        // see ingest_db_'s own comment), db() itself taken under
        // dispatch_mutex_ for the call's whole duration, same fallback
        // shape as every other db() access in this class.
        //
        // `body` is the parsed negotiate request `{repo, manifest:
        // [{path, blobId, byteLen}]}`. Requires `repo` to already exist
        // and be assigned to a workspace the caller holds at least
        // Contributor in (authorize_repo_target —
        // ingest never creates repos: repo registration
        // precedes ingest). Returns `{sessionId, wantBlobs, ttlMs}`.
        [[nodiscard]] std::expected<nlohmann::json, Error> handle_ingest_negotiate(
            Storage::Database& db, const nlohmann::json& body, const CallContext& context);

        // Verifies `body`'s sha256 against the claimed `blob_id` (a
        // mismatch is InvalidParams, not silently stored under the wrong
        // id), that `blob_id` is actually part of the session's negotiated
        // manifest, and that the caller is the session's own principal,
        // before writing to the content-addressed `blob` table via
        // Storage::store_blob (wrapped in Storage::retry_on_busy —
        // a genuinely concurrent write against `db`, unlike
        // this class's other retry_on_busy call sites which retry against
        // dispatch_mutex_-serialized db(), so a transient cross-connection
        // SQLITE_BUSY here is an expected, not a pathological, outcome).
        // Touches (refreshes) the session's TTL.
        [[nodiscard]] std::expected<void, Error> handle_ingest_blob(
            Storage::Database& db, std::string_view session_id, std::string_view blob_id, std::string_view body,
            const CallContext& context);

        // Re-checks the caller still holds Contributor in the repo's
        // workspace (a role revoked mid-upload shouldn't still be able to
        // commit), refuses if any manifest blob is still missing from the
        // `blob` table, computes the plan (Indexing::plan_remote_ingest),
        // enqueues it on the ingest worker via enqueue_ingest_job, and
        // erases the session so its id can never be replayed to commit
        // twice. Returns `{taskId}` — polled via the existing task_status
        // tool exactly like an index_directory job. `db` is only used for
        // this method's OWN reads/checks above — the enqueued
        // RemoteIngestJob always runs its actual indexing work against
        // db()/dispatch_mutex_ (job.db_mutex, set in the .cpp), unchanged:
        // that background worker already serializes correctly and is not
        // part of the gap this task fixes.
        [[nodiscard]] std::expected<nlohmann::json, Error> handle_ingest_commit(
            Storage::Database& db, std::string_view session_id, const CallContext& context);

        // The dashboard's /api/* surface, registered onto
        // run_http's httplib::Server from ApiRoutes.cpp (the third and last
        // permitted httplib TU, see the include-policy note on the forward
        // declarations above). Plain REST like the ingest routes, but with
        // the browser-facing error shape
        // `{"error":{"code":"...","message":"..."}}` — string codes, not
        // JSON-RPC ints — because the SPA's ApiError (web/api.js) is the
        // already-written reference client for it. `web/mock/*.json` is the
        // response-shape spec; implementation order:
        // Screen 5 (status) -> 0 (me) -> 1/2 (workspaces/members) -> 3
        // (projects) -> 4 (search/memories).
        void register_api_routes(RouteRecorder& http);

        // The phone channel's own routes
        // (pairing, the device list, revoke, self/forget, the plan document,
        // GET /m), registered next to register_api_routes. DeviceRoutes.cpp.
        void register_device_routes(RouteRecorder& http);
        // GET /api/agent-sessions/:id/wake-log and POST .../wake. WakeRoutes.cpp.
        void register_wake_routes(RouteRecorder& http);
        // The org chart routes under /api/workspaces/:slug/org-charts. OrgChartRoutes.cpp.
        void register_org_chart_routes(RouteRecorder& http);
        // GET /api/jobs/list, GET /api/jobs/:id, POST /api/jobs/:id/cancel|confirm|resume. JobRoutes.cpp.
        void register_job_routes(RouteRecorder& http);
        // set_org_chart_clock_for_test; 0 = the real clock. Shared so Server stays movable (std::atomic has no move constructor).
        std::shared_ptr<std::atomic<std::int64_t>> org_chart_clock_pin_ = std::make_shared<std::atomic<std::int64_t>>(0);

        // Called by every /api handler wrapper once a request
        // authenticated with a device token -- records last use (at most one
        // write per device per Storage::kDeviceTouchInterval, decided in
        // memory first so polling reads are not a WriteQueue round trip
        // each). Caller holds dispatch_mutex_. DeviceRoutes.cpp.
        void record_device_use(const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req);

        // The runner-token routes (relay, runners/me/*) refuse a
        // DEVICE token with 403 device_scope instead of the runner 401, so
        // every route outside the phone allowlist answers the same way.
        // Called by run_http's pre-request gate only after runner auth
        // already failed; takes dispatch_mutex_ for its one read, like
        // authenticate_runner_bearer. true = `res` now holds the 403.
        // DeviceRoutes.cpp.
        [[nodiscard]] bool refuse_device_token_on_runner_route(const httplib::Request& req, httplib::Response& res);

        // run_http's LAN-scope and limit
        // checks, DeviceRoutes.cpp. None of them holds dispatch_mutex_
        // except refuse_busy_ask_ai, for its one SELECT; none calls the
        // WriteQueue or holds a lock across another's acquisition.
        //   peer_address: req.remote_addr, or the test seam's address.
        //   device_clock_now: steady_clock::now, or the test seam's clock.
        //   refuse_lan_scope: writes 403 lan_scope and logs reason=lan-scope.
        //   refuse_token_lockout: true = `peer` is locked out for bad tokens
        //     and `res` holds the 429 (browser error shape when api_shape,
        //     else the /mcp-style {"error": "..."}).
        //   note_bad_token: one 401 with a token from non-loopback `peer`;
        //     logs the lockout when this one started it.
        //   admit_device_request: false = over the per-device budget, `res`
        //     holds the 429.
        //   refuse_busy_ask_ai: true = this device already has a phone-
        //     launched session that is live and mid-turn, `res` holds 409.
        [[nodiscard]] std::string peer_address(const httplib::Request& req) const;
        [[nodiscard]] std::chrono::steady_clock::time_point device_clock_now() const;
        void refuse_lan_scope(const httplib::Request& req, httplib::Response& res, std::string_view who);
        [[nodiscard]] bool refuse_token_lockout(httplib::Response& res, const std::string& peer, bool api_shape);
        void note_bad_token(const std::string& peer);
        [[nodiscard]] bool admit_device_request(const Storage::AuthenticatedPrincipal& principal, httplib::Response& res);
        [[nodiscard]] bool refuse_busy_ask_ai(const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req, httplib::Response& res);

        // Best-effort teardown for
        // the stop/kill routes above: if `session_id` has a tracked
        // worktree (worktree_sessions_), attempts remove_worktree and,
        // only on success, erases it from every tracking map. Returns
        // nullopt when this session never used a worktree at all (the
        // ordinary case, not an error); otherwise whether removal
        // actually succeeded THIS call. A `false` here is expected and
        // harmless for stop() in particular — the child process may
        // still hold the directory open (stop() only closes stdin, it
        // doesn't wait for exit) — the entry is left in place so a
        // second attempt (e.g. from kill(), or a future lifecycle-task
        // sweep) can retry; this function only guarantees removal is
        // MECHANICALLY correct when it does run.
        //
        // This grew from "mechanically
        // correct" into "policy-aware": `force` defaults to false, the
        // SAFE direction the policy requires ("a worktree with no changes
        // is removed on session end... a worktree with real work must
        // NEVER be silently deleted") — Orchestrator::is_worktree_clean
        // is checked first, and a dirty/unverifiable worktree is left
        // tracked (returns false) exactly like the retry case above,
        // rather than removed. `force=true` (an explicit, caller-opted-in
        // override — see the stop/kill routes' own `force` body field)
        // skips that check entirely.
        // `reason` (default "lifecycle";
        // "startup_reconcile" / "natural_exit" from Server.cpp) only labels the
        // `cleanup-worktree reaped|kept` lifecycle line; `keep_build_if_worktree_survives`
        // (startup reconcile only) makes a dirty/unmerged worktree keep BOTH its
        // build junction and its central build dir (see reap_one_worktree).
        // reason "natural_exit" with
        // force=false and a RESUMABLE row (status running|exited, external
        // session id and working_dir recorded) removes ONLY the build dir and
        // keeps the worktree (returns false, logged `kept ...
        // reason=natural_exit_resumable`); the 24 h stale reap and an explicit
        // delete remain what removes the tree.
        [[nodiscard]] std::optional<bool> try_cleanup_worktree(
            const std::string& session_id, bool force = false, std::string_view reason = "lifecycle",
            bool keep_build_if_worktree_survives = false);

        // A 'sleeping' row -> 'killed' (a sleeper has no process
        // to stop). False = it was not sleeping, nothing written. Called with
        // dispatch_mutex_ held, like cascade_terminate_descendants below; the
        // write's wait releases it.
        bool end_sleeping_session(const std::string& session_id, std::string_view reason);

        // Stop/kill cascades the whole subtree deepest-first and lists
        // every stopped id. Shared by the /stop and /kill routes
        // below: each calls this FIRST, on `session_id`'s own descendants
        // (Storage::list_session_descendant_ids_deepest_first), THEN runs
        // its own pre-existing, UNCHANGED body against `session_id`
        // itself — so a target that's merely tracked-but-already-exited
        // keeps behaving exactly as it did before the cascade (that
        // existing body still calls the registry unconditionally). Only
        // descendants this registry currently sees as genuinely live
        // (find() non-null AND status()==Running) are acted on and
        // returned — an already-dead-but-still-tracked descendant is
        // silently skipped, not an error, so the returned list is an
        // honest "what did this call actually stop", not "what did it
        // attempt". `hard_kill=false` mirrors /stop's own
        // close_input()-then-kill() (AgentSessionRegistry::stop());
        // `hard_kill=true` mirrors /kill's own raw TerminateProcess +
        // bounded wait_for_exit, exit code captured the same way.
        //
        // Deliberately never calls AgentSessionRegistry::erase() — same as
        // the existing single-session /stop and /kill bodies (only
        // /delete and /resume erase()) — so there is no drain-before-erase
        // step for THIS helper to own: a stopped descendant's FollowUpQueue
        // and any still-buffered output stay exactly where they already
        // live, handled the same way they always are — a later explicit
        // /delete on that descendant's own row (which DOES drain-before-
        // erase, unchanged by this task) or Tools::drain_and_reap_sessions'
        // own background pass, which already applies that same discipline
        // to any exited-but-still-tracked session it finds, regardless of
        // what stopped it. Not bypassing that logic, just never reaching
        // it from here.
        std::vector<std::string> cascade_terminate_descendants(const std::string& session_id, bool force, bool hard_kill);

        // Session resume plan — scans a freshly-drained raw
        // stdout `chunk` for the stream's `"type":"system","subtype":
        // "init"` line and attaches its `session_id` field as this Kaarne
        // session's external_session_id (update_agent_session's existing
        // set-once semantics), the identity the resume route needs to
        // `--resume` this conversation later. Buffers across calls in
        // external_session_id_scan_buf_ (a chunk boundary can land
        // mid-line) and stops scanning (erasing both maps) once found, or
        // once the buffered-but-unmatched text exceeds a sane cap (a
        // session that will never emit init isn't worth buffering
        // forever). Caller's job to only call this while
        // external_session_id_pending_capture_ still contains session_id,
        // and to hold dispatch_mutex_ (this touches both member maps and
        // the database, same contract as the SSE route's own drain block).
        void try_capture_external_session_id(const std::string& session_id, std::string_view chunk);

        // The SAME scan try_capture_external_
        // session_id above runs, pulled out as a `this`-independent
        // static so Server::run_transcript_drain (a static function,
        // deliberately reached before `this` has settled at its final
        // address — see that method's own header comment for why it takes
        // raw pointers into Server-owned state instead of a Server*) can
        // run it too, not just the SSE route's own per-connection drain.
        // This task's own diagnosis: a fast-exiting process's stdout can
        // be drained by the background transcript-drain thread's own
        // Tools::drain_and_reap_sessions call before any client's GET
        // .../events connection gets a chance — and before this task, only
        // the SSE route's own drain ever ran this scan, so a background-
        // thread-drained chunk's external_session_id was lost for good,
        // not just delayed. try_capture_external_session_id above is now a
        // one-line forwarder to this, passing `this`'s own two member
        // maps — existing behavior, existing callers, unchanged. (An
        // earlier version of this fix also had the launch/resume/interrupt
        // routes run this eagerly, synchronously, at spawn time — reworked
        // away because it introduced a worse regression under load; see
        // Server.cpp's own comment on capture_pending_
        // external_ids_from_persisted_rows, the replacement for
        // the background-thread half of this fix.)
        static void capture_external_session_id_from_chunk(
            const std::string& session_id, std::string_view chunk, Storage::WriteQueue& write_queue,
            std::unordered_map<std::string, std::string>& scan_buf, std::unordered_set<std::string>& pending_capture);

        // The /api/* counterpart of HttpServer.cpp's authenticate_bearer —
        // same Storage::authenticate_token underneath, different failure
        // surface: browser-shaped 401 bodies, plus the Screen 0
        // bootstrap signal (zero active principals -> 401 with code
        // "no_principals", checked BEFORE token validation so a fresh
        // database tells the UI to show the mint-a-principal console
        // command instead of "bad token"). Static + defined in
        // ApiRoutes.cpp; also called by run_http's pre-request gate so
        // /api/* is authenticated before any request body is read, same as
        // /mcp and the ingest routes.
        [[nodiscard]] static std::optional<Storage::AuthenticatedPrincipal> authenticate_api_bearer(
            Storage::Database& db, const httplib::Request& req, httplib::Response& res);

        // authenticate_bearer/authenticate_
        // runner_bearer used to be free functions in HttpServer.cpp's own
        // anonymous namespace, taking `Storage::Database& db` — moved to
        // private Server methods (defined in HttpServer.cpp, same TU,
        // still the one .cpp file that includes <httplib.h> — see this
        // file's own include-policy comment) so they can reach
        // dispatch_mutex_ (their own db() touch was running with NO lock at
        // all before, on an arbitrary
        // httplib worker thread) and,
        // for authenticate_bearer only, auth_cache_/auth_cache_mutex_
        // below. Not static, unlike authenticate_api_bearer above, which
        // stays static; these two need `this`. See the .cpp definitions'
        // own comments for the full reasoning.
        [[nodiscard]] std::optional<Storage::AuthenticatedPrincipal> authenticate_bearer(
            const httplib::Request& req, httplib::Response& res);
        [[nodiscard]] bool authenticate_runner_bearer(const httplib::Request& req, httplib::Response& res);

        // authenticate_bearer's own short-TTL cache,
        // keyed by the raw bearer token string. See authenticate_bearer's
        // own .cpp comment for the full reasoning (why a cache, why THIS
        // TTL, why only positive results are cached). A dedicated mutex,
        // deliberately NOT dispatch_mutex_: this cache is pure in-memory
        // bookkeeping that a cache HIT never needs db() for at all — guarding
        // it with the DB lock would force every cache hit to queue behind
        // whatever else is holding that lock, defeating the point of
        // caching in the first place. unique_ptr-wrapped for the same
        // movability reason as dispatch_mutex_ above — std::mutex has no
        // move constructor, and Server::Server(Server&&) (Server.cpp) is
        // defaulted.
        static constexpr std::chrono::seconds kAuthCacheTtl{5};
        struct CachedAuthPrincipal
        {
            Storage::AuthenticatedPrincipal principal;
            std::chrono::steady_clock::time_point expires_at;
        };
        std::unique_ptr<std::mutex> auth_cache_mutex_ = std::make_unique<std::mutex>();
        std::unordered_map<std::string, CachedAuthPrincipal> auth_cache_;

        // The worktree-board API's own
        // 60s TTL cache for Orchestrator::cache_stats(), same shape as
        // auth_cache_ just above (a dedicated mutex, deliberately NOT
        // dispatch_mutex_, so a cache HIT never queues behind whatever
        // else is holding that lock) for the identical reason: a cache
        // MISS spawns a real `sccache --show-stats` process (real IO),
        // which the calling route already runs with dispatch_mutex_
        // released (unlock_dispatch_for_slow_io) — this cache's own
        // mutex is the only lock a hit or a miss ever needs.
        static constexpr std::chrono::seconds kCacheStatsTtl{60};
        struct CachedCacheStats
        {
            Orchestrator::CacheStats stats;
            std::chrono::steady_clock::time_point expires_at;
        };
        std::unique_ptr<std::mutex> cache_stats_mutex_ = std::make_unique<std::mutex>();
        std::optional<CachedCacheStats> cache_stats_cache_;

        // Returns the cached stats if still within kCacheStatsTtl,
        // otherwise calls Orchestrator::cache_stats() fresh and caches
        // the result. The caller (the worktree-list API route) is
        // responsible for having already released dispatch_mutex_ via
        // unlock_dispatch_for_slow_io before calling this — see this
        // task's own brief: cache_stats() spawns a real process and must
        // never run under dispatch_mutex_.
        [[nodiscard]] Orchestrator::CacheStats cached_cache_stats();

        // Replaces the
        // old kBuildBudgetCensusTtl/cached_build_budget_census TTL-cache
        // wrapper around Orchestrator::census_build_budget() (a live walk
        // of EVERY build dir under build_root() on every 60s TTL miss,
        // ~39 dirs x ~3 GB, on the same disk/AV filter a gate uses): the
        // worktrees-board route and the reap tick now just READ
        // whatever build_census_thread_'s own background refresher
        // (Server::run_periodic_build_census_refresh) last wrote here —
        // never a walk of their own. `census` is nullopt until that
        // thread's first tick completes (BUILD item (3): "first request
        // before any refresh -> empty entries with censusAt null, no
        // synchronous walk"). A dedicated mutex, deliberately NOT
        // dispatch_mutex_, same reasoning as cache_stats_mutex_/
        // build_budget_census_mutex_'s old comment: a reader must never
        // queue behind whatever else is holding that lock — though in
        // practice a read here is now just a mutex lock + struct copy, no
        // filesystem IO at all, so unlock_dispatch_for_slow_io isn't even
        // needed around it.
        // `BuildCensusState` and `build_census_state_` themselves are
        // declared well ABOVE, before worktree_reap_thread_/build_census_
        // thread_ (see that declaration's own comment) — a lifetime-
        // ordering requirement, not a readability one, so they moved out
        // of this otherwise-grouped "caching" section. This comment block
        // (why the type exists, what it replaces, `census`'s nullopt
        // meaning) stays here since it's still the right place to explain
        // the WHAT; only the WHERE changed.
        //
        // A cheap mutex-lock-and-copy snapshot of build_census_state_'s
        // own current value — the worktrees-board route's (and Server::
        // run_periodic_worktree_reap's own reap tick's) one read
        // path onto the background refresher's output. nullopt exactly
        // when build_census_thread_ hasn't completed a tick yet.
        [[nodiscard]] std::optional<Orchestrator::PersistedBuildCensus> current_build_census();

        // GET /api/version's own state, also read
        // by /api/status's version.web (ApiRoutes.cpp). A stat-hash: a
        // sha256 over relative-path + size + mtime of every regular file
        // under the mounted web root, NOT file content — deliberately cheap
        // enough to need zero DB access and zero dispatch_mutex_, since the
        // whole point of this route is the desktop shell reading it before
        // it holds a token (see web_version_json()'s own comment). Guarded
        // by its own mutex for exactly that reason — never dispatch_mutex_.
        struct WebFingerprintCache
        {
            // false for a web-less kaarned (KAARNE_WEB_ROOT unset/missing at
            // scan time, same directory run_http's own mount check uses) —
            // web_version_json() then always returns JSON null, forever.
            bool web_root_present = false;
            std::string fingerprint_hex;
            std::string computed_at_iso;
            std::chrono::steady_clock::time_point last_scan{};
            bool scanned_once = false;
        };
        std::unique_ptr<std::mutex> web_fingerprint_mutex_ = std::make_unique<std::mutex>();
        std::unique_ptr<WebFingerprintCache> web_fingerprint_ = std::make_unique<WebFingerprintCache>();

        // Resolves KAARNE_WEB_ROOT (default "web") the same way run_http's
        // own static-mount setup does, walks it for the stat-hash above,
        // and returns {"fingerprint":"<hex>","computedAt":"<iso8601>"} or
        // JSON null when no web root is mounted. Rate-limited to one real
        // directory walk per ~2s (WebFingerprintCache above) so a burst of
        // /api/version or /api/status requests costs one scan, not one per
        // request; `computedAt` only advances when a re-scan's hash
        // actually differs from the cached one, so an unchanged web/ keeps
        // reporting the timestamp of its last real change — the signal
        // the desktop shell probe and the dirty-state detector
        // both consume. No DB access, no dispatch_mutex_ — safe to call
        // from both the public GET /api/version handler (HttpServer.cpp)
        // and the authed GET /api/status handler (ApiRoutes.cpp).
        [[nodiscard]] nlohmann::json web_version_json();

        // Screen 5's three /api/status inputs that only Server
        // knows (everything else on that screen comes from
        // Storage::database_status or the environment):
        //
        // The path db() was actually opened at (":memory:", a test temp
        // file, or the resolved KAARNE_PROJECT_ROOT path) — captured in
        // create() because sqlite has no portable "what file is this
        // handle" query worth adding a dependency on.
        std::string database_path_;
        // A SERVER backend's target in its credential-free display
        // form (Storage::storage_target_for_log -- "<redacted>" when unparsable), set beside
        // database_path_ (which is ":memory:" for a server backend: a DSN is never a path).
        // nullopt for SQLite, whose target IS database_path_. /api/status shows it to an admin only.
        std::optional<std::string> database_target_;

        // The env-override plumbing, read back: nullopt for
        // an ordinary interactively-launched kaarned (this very orchestrator
        // session included), set to AgentSessionRegistry's own minted
        // session_id when THIS process is the nested per-session Kaarne MCP
        // server a spawned `claude -p` session loaded — the identity a
        // future permission-prompt tool
        // needs to know WHICH pending-approval row a call belongs to.
        // Captured once in create() (env vars don't change mid-process),
        // exposed to tool handlers via ToolDeps::own_agent_session_id.
        std::optional<std::string> own_agent_session_id_;

        // The daemon is the single spawner; a nested kaarne.exe proxies over
        // HTTP — the OTHER half of the coordinates a nested process needs
        // to reach the daemon, alongside own_agent_session_id_ above.
        // nullopt for the daemon itself (which has no need of them — it
        // reaches its OWN registry directly) and for an ordinary direct-
        // handler test; set once in create(), from KAARNE_DAEMON_URL/
        // KAARNE_DAEMON_TOKEN, ONLY when own_agent_session_id_ is also set
        // (this process is a nested per-session kaarne.exe). Exposed to tool
        // handlers via ToolDeps::daemon_url/daemon_token — see tool_deps()'s
        // own comment for why the DAEMON's copy of that same ToolDeps field
        // instead resolves to http_bind_/daemon_proxy_token_ below.
        std::optional<std::string> nested_daemon_url_;
        std::optional<std::string> nested_daemon_token_;

        // Guards the pair just above
        // against the one new writer this task introduces
        // (refresh_nested_daemon_coords(), below) racing tool_deps()'s own
        // read of them. Before this task both were genuinely write-once
        // (create() sets them, nothing else ever touched them again — see
        // their own comment), so no lock was needed; refresh_nested_daemon_
        // coords() can now update them mid-process-life, called from
        // orchestrator(launch)'s own handler. In practice every real call
        // site serializes through dispatch_mutex_ already (handle_tools_call
        // holds it for the whole synchronous call), so this is belt-and-
        // braces against a future caller that doesn't, not a fix for an
        // observed race. unique_ptr-wrapped for the same movability reason
        // as dispatch_mutex_/every other mutex member in this class
        // (Server::Server(Server&&) is defaulted, Server.cpp — a bare
        // std::mutex has no move constructor at all).
        std::unique_ptr<std::mutex> nested_daemon_coords_mutex_ = std::make_unique<std::mutex>();

        // steady_clock, not system_clock: uptime must be immune to the
        // wall clock being adjusted underneath a long-running server.
        // Set once in the constructor.
        std::chrono::steady_clock::time_point start_time_;

        // "http://<bind>:<actual port>", set by run_http immediately after
        // a successful bind (so port 0 resolves to the real port) and
        // BEFORE the listen loop starts serving — every /api/status
        // handler invocation happens-after this write via the socket
        // accept, so no lock is needed. Empty until run_http runs (stdio
        // mode never sets it); /api/status renders that as null.
        //
        // This is the address LOCAL clients are
        // handed (KAARNE_DAEMON_URL, the daemon.json sidecars, tool_deps'
        // daemon_url) -- so a wildcard bind is mapped to loopback here
        // (kaarne::local_client_host_for_bind): "http://0.0.0.0:P" is not
        // connectable on Windows. http_listen_url_ below keeps the real
        // bind for /api/status and the started line.
        std::string http_bind_;
        std::string http_listen_url_;
        // http_route_table()'s lines, written by run_http before on_bound.
        std::vector<std::string> http_route_table_;

        // set_lan_scope's value (nullopt = read KAARNE_LAN_SCOPE
        // in run_http), and the scope run_http resolved -- written before
        // listen_after_bind, read-only afterwards (same happens-after-accept
        // argument as http_bind_ above).
        std::optional<LanScope> lan_scope_override_;
        LanScope lan_scope_ = LanScope::Full;

        // The /content-view/ GET handler register_content_routes returns (dispatch_mutex_
        // under its fixed label, then the view route). run_http's pre-routing hook hands it every GET under
        // kContentViewPrefix BEFORE httplib consults the static mount at "/", so nothing under <web root>/content-view/
        // is ever served. Written by register_api_routes before listen, read-only afterwards (as lan_scope_ above).
        std::function<void(const httplib::Request&, httplib::Response&)> content_view_handler_;

        // in-flight HTTP request counter for the
        // hang watchdog's own "http-pool STILL-SATURATED" check —
        // incremented/decremented around each request by run_http
        // (HttpServer.cpp's set_pre_routing_handler/set_logger), compared
        // against Storage::http_thread_pool_total() (the same worker count
        // CMakeLists.txt's CPPHTTPLIB_THREAD_POOL_COUNT override sets
        // httplib's REAL base thread count to — see that function's own
        // LockTrace.hpp comment for why this counter exists instead of
        // asking httplib directly: the vendored 0.51.0 ThreadPool exposes
        // no occupancy introspection at all). Stays 0, harmlessly, in a
        // stdio-only process (nothing ever increments it) — unique_ptr-
        // wrapped for the same movability reason as dispatch_mutex_ above
        // (std::atomic has no move constructor).
        std::unique_ptr<std::atomic<int>> http_in_flight_ = std::make_unique<std::atomic<int>>(0);

        // The shared secret
        // a nested kaarne.exe presents (as a Bearer token, "KAARNE_DAEMON_
        // TOKEN" in its own environment) to this daemon's own internal
        // "/internal/agent-processes..." routes (register_api_routes,
        // ApiRoutes.cpp) when proxying an AgentSessionRegistry operation it
        // can no longer perform against its own, invisible-to-this-process
        // registry. Generated once, in create(), ONLY for the dashboard/
        // HTTP process (same is_dashboard_process gate periodic backup
        // already uses) — empty for a nested process or a direct-handler
        // test, which never serves these routes at all. Deliberately NOT a
        // Storage::PrincipalStore token: this gates "is this caller one of
        // my own spawned descendants," not "which human/principal is this"
        // — see RegistryProxyClient.hpp's own file comment for the fuller
        // reasoning (Worktree.hpp argues against a
        // new per-session scoped-token mechanism). Regenerated on every
        // daemon restart — a session spawned under a previous daemon
        // lifetime whose own KAARNE_DAEMON_TOKEN env var still holds the old
        // value simply can't proxy anymore until it's relaunched, a known,
        // disclosed limitation of a process-lifetime secret, not a silent
        // one.
        std::string daemon_proxy_token_;

        // See DeviceChannelState above. Created
        // with every Server (default member initializer), so no constructor
        // changes; shared_ptr keeps Server movable with an incomplete type.
        std::shared_ptr<DeviceChannelState> device_channel_ = make_device_channel_state();

        // Names a silent hang: every 5s (Storage::hang_watchdog_sample_ms(),
        // KAARNE_HANG_WATCHDOG_SAMPLE_MS-overridable), samples dispatch_
        // holder_/write_queue_'s current job/http_in_flight_ and, for
        // whichever has been stuck longer than Storage::
        // hang_watchdog_threshold_ms() (KAARNE_HANG_WATCHDOG_MS, default
        // 30000), writes a rate-limited (60s) log line — plus, on the
        // FIRST crossing of a dispatch_mutex hold specifically, a minidump
        // (see run_hang_watchdog's own Server.cpp comment for the full
        // per-category shape). Started in Server::create() for EVERY
        // process with a real database file (dashboard AND nested stdio
        // sidecars alike — a sidecar's own dispatch_
        // mutex_ can wedge just as the daemon's can, and its dump belongs
        // under ITS OWN .kaarne, not the shared root's), never for
        // ":memory:" test servers.
        //
        // Declared LAST, deliberately: it is the one thread that reads
        // dispatch_holder_/write_queue_/http_in_flight_ (all declared
        // well above) without ever taking dispatch_mutex_ itself
        // (a new std::jthread member must be declared AFTER
        // everything its body touches, so reverse destruction order joins
        // THIS thread before any of those die even if the explicit
        // request_stop()+join() in ~Server() — belt and braces, same
        // posture as worktree_reap_thread_/build_census_thread_ — were
        // somehow skipped). Static, captures no `this` (same reasoning as
        // every other periodic thread here: Server::create() returns
        // Server by value, so nothing may bind to `this` before the
        // object has settled at its final address) — only heap-stable raw
        // pointers (dispatch_holder_.get(), write_queue_.get(),
        // http_in_flight_.get()), same as ingest_queue_.get()/
        // directory_queue_.get() already are for their own workers.
        std::jthread hang_watchdog_thread_;

        // FREEZE-TRAP (Mcp/FreezeTrap.hpp): the lock-free
        // freeze watchdog, owned by the first daemon Server in the process
        // (FreezeTrap::claim_process_trap). It reads only process-global
        // atomics, never this Server, so a move cannot dangle it. Stopped
        // first in ~Server, after the selftest holder below.
        std::unique_ptr<FreezeTrap::Trap> freeze_trap_;

        // KAARNE_FREEZE_TRAP_SELFTEST=1 only: holds the real dispatch_mutex_
        // for FreezeTrap::kSelftestHoldMs (Server.cpp
        // freeze_trap_selftest_hold). Captures only heap-stable pointers.
        std::jthread freeze_trap_selftest_thread_;

        // The daemon-side push tick. PushPublisher used to be fed only from an open
        // GET /api/events stream's tick, so a pocketed phone (page hidden, stream closed) was pushed only while
        // some stream of that member -- or an admin's -- happened to be open. This thread runs the SAME watermark
        // scan (event_stream_tick) for every active member with its own per-member watermarks and feeds the SAME
        // process-wide PushPublisher the streams feed, so the event-id de-duplication and the per-member 60 s
        // window hold across both. Started by register_api_routes (HTTP processes only, never a stdio sidecar or
        // a ":memory:" test Server); not started at all -- no thread, no timer -- while KAARNE_PUSH_URL is unset. Period:
        // KAARNE_EVENT_STREAM_TICK_MS, the stream tick's knob (default 2 s). Declared AFTER everything its body
        // touches and stopped+joined first in ~Server().
        std::shared_ptr<std::atomic<std::int64_t>> push_tick_scans_ = std::make_shared<std::atomic<std::int64_t>>(0);
        std::jthread push_tick_thread_;
        void run_push_tick(std::stop_token stop_token);

        // STARTUP RESUME
        // (policy: Orchestrator::classify_startup_resume / run_paced_startup_resumes, AgentSessionRegistry.hpp).
        // create() fills startup_resume_candidates_ with the rows its startup reconcile flipped that are to be
        // respawned (their worktrees are left out of that startup's cleanup). run_http calls
        // start_startup_resumes() once bound (http_bind_ and the daemon token are known, the drain is running,
        // final address); it takes the list once, so a second call starts nothing. Each resume runs
        // resume_route_body_ -- the POST /api/agent-sessions/:id/resume handler itself, stored by
        // register_api_routes, never a copy -- under dispatch_mutex_, at most Orchestrator::
        // kStartupResumesPerSecond per second. Declared after everything its body touches and
        // stopped+joined in ~Server() before the shutdown drain.
        std::vector<Orchestrator::StartupResumeCandidate> startup_resume_candidates_;
        // AGENT-HOST (session id, attached client pid) of
        // every 'running' host row create()'s adopt pass found held by another live client (a second daemon): left
        // 'running', never R-resumed, surfaced on GET /api/status as agentHostsAttachedElsewhere. Written once by
        // create() before anything serves, read-only afterwards.
        std::vector<std::pair<std::string, std::uint64_t>> agent_hosts_attached_elsewhere_;
        std::function<void(const Storage::AuthenticatedPrincipal&, const httplib::Request&, httplib::Response&)> resume_route_body_;
        // run_wake_pass with deps.resume_session_for_wake wired to
        // resume_route_body_. Requires dispatch_mutex_ held by this thread.
        [[nodiscard]] Tools::WakePassReport run_wake_pass_on_tick(ToolDeps& deps, Tools::WakeSchedulerState& state);
        // run_api_resume_pass with the same resume launcher. Requires dispatch_mutex_
        // held by this thread.
        [[nodiscard]] Tools::ApiResumePassReport run_api_resume_pass_on_tick(ToolDeps& deps, Tools::ApiResumeState& state);
        // The daemon's one resume launcher (resume_route_body_) into deps.resume_session_for_wake: the wake pass and
        // the auto-resume pass share it.
        void wire_resume_session_for_wake(ToolDeps& deps);
        std::jthread startup_resume_thread_;
        void start_startup_resumes();

        // The digest/recall a Codex session's turns carry
        // (CodexMemoryContext.hpp). Started by register_api_routes (the process serving routes: the daemon, which
        // owns every Codex session's delivery worker) and installed on agent_session_registry_ as its
        // MemoryContextProvider; its thread runs the session tool's handlers under dispatch_mutex_. Declared after
        // everything its runner touches and stopped+joined in ~Server() with the other
        // dispatch_mutex_ threads, before the registry's workers stop (they then get an Error at once).
        std::shared_ptr<MemoryContextService> memory_context_service_;
        void start_memory_context_service();
        void run_startup_resumes(std::stop_token stop_token, std::vector<Orchestrator::StartupResumeCandidate> candidates,
            std::function<void(const Storage::AuthenticatedPrincipal&, const httplib::Request&, httplib::Response&)> resume_route);

    public:
        // Passes of the push tick that actually scanned the database (a pass with the relay URL unset does not
        // count). Test observable for "unset = no work".
        [[nodiscard]] std::int64_t push_tick_scans() const noexcept
        {
            return push_tick_scans_ ? push_tick_scans_->load() : 0;
        }

    private:
        // PUBLIC, same rationale ScopedMutexHoldTimer's
        // own declaration comment above gives for itself — lets a doctest
        // drive this exact production logic directly, against bare
        // Storage::ActivityMarker/Storage::WriteQueue/std::atomic<int>
        // instances it constructs itself and a std::jthread it owns, with
        // no real Server (and so no access to its private dispatch_holder_/
        // write_queue_/http_in_flight_) needed at all (tests/
        // hang_watchdog_test.cpp) — every production caller (Server::create,
        // above) is unaffected; this only widens who else can reach it.
        public:
        static void run_hang_watchdog(
            std::stop_token stop_token, Storage::ActivityMarker* dispatch_holder, Storage::WriteQueue* write_queue,
            std::atomic<int>* http_in_flight, bool is_dashboard_process);
        // COMMIT-WATCHDOG: the same loop with the commit watchdog ticked on its sampling pass (nullptr =
        // none). run_hang_watchdog keeps its five-argument shape for its callers (a std::jthread cannot bind a defaulted
        // argument); Server::create starts this one in the daemon process.
        static void run_hang_watchdog_with_commit(
            std::stop_token stop_token, Storage::ActivityMarker* dispatch_holder, Storage::WriteQueue* write_queue,
            std::atomic<int>* http_in_flight, bool is_dashboard_process, std::shared_ptr<CommitWatchdog> commit_watchdog);
        private:
    };
} // namespace kaarne::Mcp
