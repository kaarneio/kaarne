// SPDX-License-Identifier: AGPL-3.0-or-later
// A fresh reader grepping for `class
// HttpServer` finds nothing here — this file holds Server::run_http and its
// supporting route handlers, not a second class. The split from Server.cpp
// is the project's include policy working as designed:
// <httplib.h> is a heavy vendored header, and this is
// the one .cpp file that includes it, so nothing else in Mcp/ pays for it.
// One class (Server), two translation units — deliberate, staying this way.

#include "kaarne/Env.hpp"
#include "kaarne/FreezeSignals.hpp"
#include "kaarne/KaarneInitMcpJson.hpp"
#include "kaarne/Brand.hpp"
#include "kaarne/LogPath.hpp" // explicit_private_kaarne_home() gates the boot backfill
#include "kaarne/Net.hpp" // is_loopback_peer, local_client_host_for_bind
#include "kaarne/Mcp/BuildInfo.hpp"
#include "kaarne/Mcp/ContentRoutes.hpp" // The /content-view/ answers of the pre-/post-routing hooks
#include "kaarne/Mcp/DaemonJobTrace.hpp" // GET /api/version `job` // local_identity_json (GET /api/version identity)
#include "kaarne/Mcp/HealthJson.hpp" // GET /api/version `health`
#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Mcp/WebRoot.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp" // interrupt_helper_startup_line (the startup line text)
#include "kaarne/Orchestrator/RegistryProxyClient.hpp" // keep-alive constants shared with the proxy client
#include "kaarne/Orchestrator/RootsConfig.hpp" // kaarne_home_dir() for the boot-time home sidecar refresh
#include "kaarne/ShutdownTrail.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/LockTrace.hpp" // Storage::current_process_id (GET /api/version pid)
#include "kaarne/Storage/PrincipalStore.hpp"
#include "kaarne/Storage/RunnerStore.hpp"
#include "kaarne/Utf8Path.hpp"
#include "kaarne/Version.hpp"

// Resolving the sibling kaarne-interrupt-
// helper.exe below needs GetModuleFileNameW, same WIN32_LEAN_AND_MEAN/
// NOMINMAX-guarded include ProcessSupervisor.cpp/Worktree.cpp already use
// for the identical "find my own running exe's directory" need -- defined
// here, before httplib.h's own winsock2.h include below, so Windows.h
// never pulls in the legacy winsock.h that would collide with it.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#endif

// httplib.h's own `if (SOME_TIMEOUT_MACRO > 0)` pattern trips MSVC's
// "conditional expression is constant" warning under /W4 — genuinely benign
// and not something we can fix by editing a vendored, CPM-fetched header.
// Scoped to this include only (same pattern already used in
// Embedding/HttpProvider.cpp, the only other consumer of httplib.h).
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <cctype>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>

namespace kaarne::Mcp
{
    namespace
    {
        // See run_http's set_socket_options call.
        void listener_socket_options(socket_t sock)
        {
#ifdef _WIN32
            httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
            httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
        }

        // Part of the HTTP hardening trio (payload limit, read timeout, keep-alive): 100 MB
        // (httplib's own default) is generous for a single JSON-RPC tool
        // call but the honest ceiling for what /mcp accepts until the
        // actual byte-upload routes exist — those get their own,
        // larger limit when they're built, not this one silently raised
        // for them ahead of time.
        constexpr std::size_t kMaxPayloadLength = 100 * 1024 * 1024;

        // Raised from httplib's 5-second default — verified
        // to be plenty for a JSON-RPC round trip but hostile to any
        // slower upload; 60s is "upload-honest" without being unbounded.
        constexpr int kReadTimeoutSeconds = 60;

        // Early 4xx answers and connection reset: the pre-routing and pre-request
        // gates answer (401/403/429, and 404 for an unmatched route) BEFORE
        // httplib reads the request body. httplib 0.51.0 puts
        // `Connection: close` on every >=400 (write_response_core) and then
        // skips its own drain of the unread body when the response says close
        // (process_request's tail: "If the response has committed the
        // connection to close, there is no next request to protect"), so it
        // closes the socket with the body unread. A body segment that lands
        // after that close draws a TCP RST, and on Windows the RST throws away
        // the 4xx the client had already received: the client sees a
        // connection error (httplib: Error::Read) instead of the answer.
        //
        // Fix, with httplib's own hooks only: the post-routing hook below runs
        // inside write_response_core after that header is set and before the
        // headers are serialised. For a request that went through routing,
        // whose body is still unread and small (a Content-Length within this
        // cap, no Transfer-Encoding), it takes `Connection: close` back off.
        // httplib's drain then reads and discards the body (nothing is
        // buffered), and the connection follows the request's own rules: a
        // `Connection: close` / HTTP/1.0 request is closed right after the
        // drain, a keep-alive one stays usable because its body has been
        // consumed. A larger or chunked body keeps the immediate close, so an
        // unauthenticated caller still cannot make the server read a big
        // upload.
        constexpr std::size_t kEarlyResponseDrainMaxBytes = 1024 * 1024;

        // Set on the Response by the pre-routing handler (the first hook
        // routing() runs) and removed by the post-routing hook before anything
        // is written, so it never reaches the wire. It tells the post-routing
        // hook that the request went through routing: process_request's own
        // early answers (malformed request line or headers, 414, 416, Expect)
        // return without the drain step, so their `Connection: close` must stay.
        constexpr const char* kRoutedMarkerHeader = "X-Kaarne-Internal-Routed";

        [[nodiscard]] bool early_response_should_drain_body(const httplib::Request& req, const httplib::Response& res)
        {
            // body_consumed_ is the flag httplib's own drain step tests (a public
            // member of httplib::Request).
            if (req.body_consumed_ || res.get_header_value("Connection") != "close" || req.has_header("Transfer-Encoding"))
            {
                return false;
            }
            const auto length = req.get_header_value_u64("Content-Length");
            return length > 0 && length <= kEarlyResponseDrainMaxBytes;
        }

        // The daemon's pool, built here
        // instead of by httplib's own default new_task_queue, for two
        // reasons: (1) its (base, max) come from Storage::http_thread_pool_
        // total()/_max() at RUNTIME, the same numbers the self-check and the
        // long-poll budget read, and overridable by a test; (2) it counts
        // WORKER occupancy per whole connection job (keep-alive idle
        // included), which the per-request http_in_flight_ counter can't see,
        // and marks each worker thread so a long-poll can tell it is holding
        // a pool worker (Storage::LongPollSlot). The ThreadPool itself is
        // httplib's own, unchanged; this only wraps each job.
        class CountingTaskQueue final : public httplib::TaskQueue
        {
        public:
            CountingTaskQueue(std::size_t base, std::size_t max) : pool_(base, max) {}

            bool enqueue(std::function<void()> fn) override
            {
                return pool_.enqueue([fn = std::move(fn)]() {
                    Storage::set_current_thread_is_http_worker(true);
                    Storage::note_http_worker_job_begin();
                    struct JobEnd
                    {
                        ~JobEnd() { Storage::note_http_worker_job_end(); }
                    } job_end;
                    fn();
                });
            }

            void shutdown() override { pool_.shutdown(); }
            void on_idle() override { pool_.on_idle(); }

        private:
            httplib::ThreadPool pool_;
        };

        // The client's reuse window must stay strictly under the server's
        // own keep-alive timeout, or a pooled connection could be reused
        // just as the daemon closes it (RegistryProxyClient.hpp's own
        // comment on these constants).
        static_assert(Orchestrator::kProxyKeepAliveReuseWindow < std::chrono::seconds(Orchestrator::kDaemonKeepAliveTimeoutSeconds));

        std::atomic<long long> http_connect_probe_interval_ms_override{0};
        constexpr std::chrono::milliseconds kDefaultHttpConnectProbeInterval{30000};
        constexpr std::chrono::milliseconds kHttpConnectProbeTimeout{3000};
        constexpr long long kHttpConnectProbeSlowConnectMs = 1000;
        constexpr long long kHttpConnectProbeSlowHttpMs = 2000;
        constexpr std::chrono::seconds kHttpConnectProbeLogInterval{60};

        [[nodiscard]] std::string describe_probe(const HttpConnectProbeResult& result)
        {
            std::string text = "tcp=";
            if (result.tcp_skipped)
            {
                text += "skipped";
            }
            else if (result.tcp_ok)
            {
                text += "ok";
            }
            else
            {
                text += "error=" + std::to_string(result.tcp_error);
                switch (result.tcp_error)
                {
                case 10055: text += "(WSAENOBUFS:ephemeral-port-exhaustion?)"; break;
                case 10048: text += "(WSAEADDRINUSE:ephemeral-port-exhaustion?)"; break;
                case 10061: text += "(WSAECONNREFUSED)"; break;
                case 10060: text += "(WSAETIMEDOUT:no-accept-in-time)"; break;
                default: break;
                }
            }
            text += " connectMs=" + std::to_string(result.connect_ms) + " http=" + (result.http_ok ? std::string("ok") : result.http_error)
                + " httpMs=" + std::to_string(result.http_ms) + " workers=" + std::to_string(Storage::http_workers_busy()) + "/"
                + std::to_string(Storage::http_thread_pool_max()) + " longPolls=" + std::to_string(Storage::http_long_polls_in_flight())
                + "/" + std::to_string(Storage::http_long_poll_budget());
            return text;
        }

#ifdef _WIN32
        // A deploy can copy
        // the daemon executable into production without its sibling kaarne-interrupt-
        // helper.exe, and nothing
        // notices -- AgentProcess::interrupt() just fails silently,
        // collapsed into ApiRoutes.cpp's generic 404 with no log line at
        // all. This makes that failure mode visible in server.log at
        // startup instead of only discoverable by someone noticing
        // interrupt stopped working. Windows-only, matching
        // ProcessSupervisor.cpp's own interrupt_helper_path(): the helper
        // process is a Windows-only console-attach mechanism (Linux/macOS
        // deliver SIGINT directly, no sibling binary involved), so there is
        // nothing to check for on those platforms.
        [[nodiscard]] std::string interrupt_helper_line_for_self()
        {
            const std::filesystem::path self_path = Platform::self_exe();
            // An unresolvable own path is an empty directory: "can't confirm present", the MISSING line.
            // The helper's one file name counts, an old-named file does not; the line
            // names that file (Orchestrator::interrupt_helper_startup_line, pinned there).
            return Orchestrator::interrupt_helper_startup_line(self_path.empty() ? std::filesystem::path() : self_path.parent_path());
        }
#endif

        // RFC 6750 S2.1/RFC 7235
        // S2.1 both define the auth-scheme token ("Bearer") as
        // case-insensitive — a client sending "bearer <token>" or "BEARER
        // <token>" is spec-conformant, but the old exact `starts_with("Bearer
        // ")` check refused it as a malformed header regardless. Only the
        // seven-char scheme word is folded here; the token after the space
        // is opaque and returned exactly as received.
        [[nodiscard]] std::optional<std::string_view> bearer_token(std::string_view auth_header)
        {
            constexpr std::string_view kScheme = "bearer";
            if (auth_header.size() <= kScheme.size() || auth_header[kScheme.size()] != ' ')
            {
                return std::nullopt;
            }
            const std::string_view scheme = auth_header.substr(0, kScheme.size());
            const bool matches = std::equal(scheme.begin(), scheme.end(), kScheme.begin(), [](unsigned char a, unsigned char b) {
                return std::tolower(a) == b;
            });
            if (!matches)
            {
                return std::nullopt;
            }
            return auth_header.substr(kScheme.size() + 1);
        }

        // The ingest routes are plain REST, not JSON-RPC —
        // unlike POST /mcp, there's no JSON-RPC envelope to carry an error
        // code inside a 200, so every failure becomes a real HTTP status.
        // Only the codes ingest handlers actually return are mapped;
        // anything else is a genuine bug (an ingest handler returning a
        // JSON-RPC-only code like ParseError) and 500 is the honest answer
        // for "this shouldn't happen," not silent 200.
        [[nodiscard]] int ingest_error_status(int code)
        {
            switch (code)
            {
            case ErrorCode::InvalidParams:
                return 400;
            case ErrorCode::Forbidden:
                return 403;
            case ErrorCode::NotFound:
                return 404;
            case ErrorCode::PayloadTooLarge:
                return 413;
            default:
                return 500;
            }
        }

        void write_ingest_error(httplib::Response& res, const Error& error)
        {
            res.status = ingest_error_status(error.code);
            res.set_content(nlohmann::json{{"error", error.message}}.dump(), "application/json");
        }
    } // namespace

    std::chrono::milliseconds http_connect_probe_interval()
    {
        const long long overridden = http_connect_probe_interval_ms_override.load();
        return overridden > 0 ? std::chrono::milliseconds(overridden) : kDefaultHttpConnectProbeInterval;
    }

    void set_http_connect_probe_interval_for_test(std::chrono::milliseconds interval)
    {
        http_connect_probe_interval_ms_override.store(interval.count());
    }

    // See this function's own declaration comment (Server.hpp).
    HttpConnectProbeResult probe_http_connection(const std::string& host, int port, std::chrono::milliseconds timeout)
    {
        HttpConnectProbeResult result;
#ifdef _WIN32
        {
            const auto started = std::chrono::steady_clock::now();
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(static_cast<u_short>(port));
            if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1)
            {
                result.tcp_ok = true;
                result.tcp_skipped = true; // not an IPv4 literal -- stage 2 still runs
            }
            else
            {
                // A plain SOCKET, never inherited (WSASocketW's
                // WSA_FLAG_NO_HANDLE_INHERIT), closed on every path below.
                const SOCKET sock = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
                if (sock == INVALID_SOCKET)
                {
                    result.tcp_error = WSAGetLastError();
                }
                else
                {
                    u_long non_blocking = 1;
                    (void)ioctlsocket(sock, FIONBIO, &non_blocking);
                    if (::connect(sock, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0)
                    {
                        result.tcp_ok = true;
                    }
                    else if (const int error = WSAGetLastError(); error != WSAEWOULDBLOCK)
                    {
                        result.tcp_error = error;
                    }
                    else
                    {
                        fd_set writable;
                        fd_set failed;
                        FD_ZERO(&writable);
                        FD_ZERO(&failed);
                        FD_SET(sock, &writable);
                        FD_SET(sock, &failed);
                        const long long ms = timeout.count();
                        timeval limit{static_cast<long>(ms / 1000), static_cast<long>((ms % 1000) * 1000)};
                        const int ready = ::select(0, nullptr, &writable, &failed, &limit);
                        if (ready == 0)
                        {
                            result.tcp_error = WSAETIMEDOUT;
                        }
                        else if (ready == SOCKET_ERROR)
                        {
                            result.tcp_error = WSAGetLastError();
                        }
                        else if (FD_ISSET(sock, &failed))
                        {
                            int so_error = 0;
                            int length = sizeof(so_error);
                            (void)getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error), &length);
                            result.tcp_error = so_error != 0 ? so_error : WSAECONNREFUSED;
                        }
                        else
                        {
                            result.tcp_ok = true;
                        }
                    }
                    (void)closesocket(sock);
                }
            }
            result.connect_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        }
#else
        result.tcp_ok = true;
        result.tcp_skipped = true;
#endif
        const auto http_started = std::chrono::steady_clock::now();
        httplib::Client client(host, port);
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(timeout);
        const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(timeout - seconds);
        client.set_connection_timeout(static_cast<time_t>(seconds.count()), static_cast<time_t>(micros.count()));
        client.set_read_timeout(static_cast<time_t>(seconds.count()), static_cast<time_t>(micros.count()));
        client.set_write_timeout(static_cast<time_t>(seconds.count()), static_cast<time_t>(micros.count()));
        auto response = client.Get("/healthz");
        result.http_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - http_started).count();
        if (!response)
        {
            result.http_error = httplib::to_string(response.error());
        }
        else if (response->status != 200)
        {
            result.http_error = "HTTP " + std::to_string(response->status);
        }
        else
        {
            result.http_ok = true;
        }
        return result;
    }

    // Shared by the pre-request bearer check (which only needs to
    // decide accept/reject before the body is read) and the /mcp POST
    // handler itself (which needs the actual principal to build
    // CallContext). Duplicates one indexed token lookup per request
    // rather than inventing a place to stash AuthenticatedPrincipal
    // between the two callbacks — httplib::Request has no generic
    // per-request user-data slot, and repurposing one of its route-
    // matching fields (e.g. path_params) for that would be a stranger
    // reader-facing surprise than one extra SELECT.
    //
    // nullopt means res has already been populated with the right
    // status/headers/body and the caller must stop processing this
    // request — same "one message for unknown/malformed/revoked"
    // conflation Storage::authenticate_token already applies, now also
    // carrying the WWW-Authenticate header
    // (RFC 7235 says a 401 SHOULD include it).
    //
    // A private Server METHOD, not a free
    // function in the anonymous namespace above — it used to be one,
    // but it needs `this` now for two reasons: (1) dispatch_mutex_.
    // This runs on an arbitrary httplib worker thread, called both from
    // run_http's own pre-request gate (before route matching even picks
    // a handler) and again from POST /mcp's and every /v1/ingest/*
    // route's own re-derivation — every one of those call sites used to
    // touch db() via Storage::authenticate_token with NO lock at all,
    // silently relying on sqlite's own serialized-mode thread-safety to
    // paper over the codebase's documented "db() only touched under
    // dispatch_mutex_" invariant. The
    // lock is scoped tightly around the SELECT itself, not the whole
    // method — authenticate_token is a single indexed lookup, genuinely
    // cheap, so widening dispatch_mutex_'s coverage to include
    // it is a bounded, deliberate cost, the opposite direction from
    // narrowing that lock but not in tension with it: the narrowing moved
    // SLOW I/O out from under the lock, this adds one FAST SELECT
    // under it. (2) auth_cache_/auth_cache_mutex_, next.
    //
    // A short-TTL cache in front of the SELECT,
    // keyed by the raw bearer token. authenticate_bearer already runs
    // TWICE per /mcp or /v1/ingest/* request (the pre-request gate, then
    // the handler's own re-derivation — the comment above explains why
    // neither trusts the other), so a single request already pays for
    // two lookups of the SAME token; a multi-request burst from the same
    // caller (an ingest session's negotiate/blob*N/commit sequence, in
    // particular) re-runs it many more times than that. Hit path never
    // touches db() at all — no dispatch_mutex_ needed, cache membership is
    // checked under its own auth_cache_mutex_ instead, so a hot cache
    // never contends with the DB lock every other request path shares.
    // kAuthCacheTtl (Server.hpp) is deliberately short: long enough to
    // collapse a burst, short enough that a just-revoked token keeps
    // working for at most that many more seconds — an accepted,
    // documented staleness window, not an oversight. Only successful
    // lookups are cached; a miss/revoked/error result is never stored,
    // so an attacker probing invalid tokens gets no caching benefit and
    // a legitimately revoked token's cache entry simply expires rather
    // than needing active invalidation. An expired entry
    // is checked-and-ignored on lookup above, never trusted stale, but
    // was never actually REMOVED until now — the insert path below
    // sweeps expired entries every time it adds one, so the map can't
    // grow unboundedly over server lifetime even for a large population
    // of never-reused tokens.
    std::optional<Storage::AuthenticatedPrincipal> Server::authenticate_bearer(const httplib::Request& req, httplib::Response& res)
    {
        const std::string auth_header = req.get_header_value("Authorization");
        const auto token = bearer_token(auth_header);
        if (!token)
        {
            res.status = 401;
            res.set_header("WWW-Authenticate", "Bearer");
            res.set_content(
                nlohmann::json{{"error", "missing or malformed Authorization header (expected \"Bearer <token>\")"}}.dump(),
                "application/json");
            return std::nullopt;
        }

        const std::string token_key{*token};
        {
            const std::lock_guard<std::mutex> cache_lock(*auth_cache_mutex_);
            if (auto it = auth_cache_.find(token_key);
                it != auth_cache_.end() && it->second.expires_at > std::chrono::steady_clock::now())
            {
                return it->second.principal;
            }
        }

        // IIFE so the ScopedMutexHoldTimer's scope is exactly the
        // Storage:: call and nothing else — same "lock, do the one DB
        // thing, release" shape as every other narrowly-scoped
        // dispatch_mutex_ acquisition in this codebase.
        auto authed = [&] {
            const ScopedMutexHoldTimer db_lock(
                *dispatch_mutex_, "HTTP auth authenticate_bearer", dispatch_holder_.get());
            return Storage::authenticate_token(db(), *token);
        }();
        if (!authed)
        {
            res.status = 500;
            res.set_content(nlohmann::json{{"error", "internal error while authenticating"}}.dump(), "application/json");
            return std::nullopt;
        }
        if (!*authed)
        {
            res.status = 401;
            res.set_header("WWW-Authenticate", "Bearer");
            res.set_content(nlohmann::json{{"error", "invalid or revoked token"}}.dump(), "application/json");
            return std::nullopt;
        }

        {
            const std::lock_guard<std::mutex> cache_lock(*auth_cache_mutex_);
            // Nothing else
            // ever removes an expired entry — a token that's looked up
            // once and never reused would sit in auth_cache_ forever,
            // unbounded growth over server lifetime. Piggyback a sweep on
            // this insert path instead of a separate timer/thread: every
            // successful auth (the only path that grows the map) also
            // evicts whatever's already expired, under the same lock we're
            // already holding to do the insert. This map is small and
            // low-traffic (an admin-managed principal set today), so an
            // O(map size) pass here is cheap and never shows up on the hot
            // cache-HIT path above, which doesn't take this lock's write
            // side at all.
            std::erase_if(auth_cache_, [now = std::chrono::steady_clock::now()](const auto& entry) {
                return entry.second.expires_at <= now;
            });
            auth_cache_[token_key] =
                CachedAuthPrincipal{.principal = **authed, .expires_at = std::chrono::steady_clock::now() + kAuthCacheTtl};
        }

        return **authed;
    }

    // The ONE /api/ route that authenticates
    // with a runner's own bearer token instead of a principal's —
    // GET /api/runners/me/commands, the outbound command channel's
    // own poll. Every other /api/runners/* route (admin minting/
    // listing/revoking/hand-queuing) stays principal-gated like the
    // rest of /api/ below; a runner token must never pass THAT gate,
    // same as a principal's own token must never pass this one.
    // Mirrors authenticate_bearer's own shape one-for-one (early
    // gate here decides accept/reject before the body would be
    // read; ApiRoutes.cpp's own runner_authed re-checks to get the
    // actual RunnerRow, same double-check the principal path above
    // already accepts as its own cost).
    //
    // Same move-to-method-for-dispatch_mutex_ reasoning as
    // authenticate_bearer just above — NOT given a TTL cache of its own,
    // deliberately: only
    // authenticate_token/authenticate_bearer are cached, and the runner
    // token path is a much lower-traffic surface (one poll route, one
    // relay-suffix route, one reconcile route) than every /mcp and
    // /v1/ingest/* call — not worth the extra cache-invalidation surface
    // for a path this cold. If that changes, this is the same shape to
    // copy.
    bool Server::authenticate_runner_bearer(const httplib::Request& req, httplib::Response& res)
    {
        const std::string auth_header = req.get_header_value("Authorization");
        const auto token = bearer_token(auth_header);
        if (!token)
        {
            res.status = 401;
            res.set_header("WWW-Authenticate", "Bearer");
            res.set_content(
                nlohmann::json{{"error", "missing or malformed Authorization header (expected \"Bearer <token>\")"}}.dump(),
                "application/json");
            return false;
        }
        auto runner = [&] {
            const ScopedMutexHoldTimer db_lock(
                *dispatch_mutex_, "HTTP auth authenticate_runner_bearer", dispatch_holder_.get());
            return Storage::authenticate_runner_token(db(), *token);
        }();
        if (!runner)
        {
            res.status = 500;
            res.set_content(nlohmann::json{{"error", "internal error while authenticating"}}.dump(), "application/json");
            return false;
        }
        if (!*runner)
        {
            res.status = 401;
            res.set_header("WWW-Authenticate", "Bearer");
            res.set_content(nlohmann::json{{"error", "invalid or revoked runner token"}}.dump(), "application/json");
            return false;
        }
        return true;
    }

    // See the declaration's own comment
    // (Server.hpp) for the full "why": a startup backfill for rows that
    // already existed when THIS daemon process booted, so a session
    // revived later via interrupt-respawn/resume-restart — or
    // even one whose nested kaarne.exe boots again before either of those
    // ever fires — finds a sidecar already sitting in its working dir.
    //
    // The per-session sweep just
    // below is necessary but not sufficient: a primary checkout's
    // .kaarne/daemon.json (e.g. C:\Projects\app\.kaarne\daemon.json) would sit
    // untouched across daemon restarts, because the
    // operator's own primary checkout is never an agent_session row at
    // all — nobody orchestrator-launches INTO it, the operator's own IDE/
    // session just runs there directly — so this sweep never reaches it.
    // Two more phases now run after it, both best-effort/never-fatal, same
    // posture as the sweep above:
    //   Phase 2: the daemon's own KAARNE_PROJECT_ROOT (same env var
    //     Server::create's own `!own_agent_session_id_env` block already
    //     treats as "the daemon's own checkout" a few hundred lines up).
    //   Phase 3: every already-provisioned worktree under
    //     Orchestrator::central_worktrees_root() — a bounded, exactly-
    //     two-level walk (repo-slug dir, then worktree dir; never
    //     recurses past that), matching create_worktree's own fixed
    //     layout (`central_worktrees_root() / repo_dir_name / name`,
    //     Worktree.hpp's own worktree_build_dir comment). "Already-
    //     provisioned" means the worktree already has a `.kaarne/`
    //     subdirectory of its own; one that was created but never
    //     actually used gets no sidecar written into it here.
    //     Orchestrator::is_kaarne_provisioned_linked_worktree (exported for
    //     this call site — previously local to Worktree.cpp) is the same
    //     positive "is this really a Kaarne-provisioned linked worktree,
    //     not some other directory that merely sits under the root"
    //     guard refresh_worktree_presets already requires before touching
    //     anything under a worktree path — required here for the same
    //     reason: this writes a live bearer credential, never into a
    //     directory this codebase didn't itself provision.
    // Both phases are ADDITIVE to the sweep below, never a replacement —
    // a quick-chat scratch dir or an explicit workingDir outside both of
    // them (a real, supported launch shape, ApiRoutes.cpp's own POST
    // /api/agent-sessions comment) is still only ever covered by the
    // per-session sweep, unchanged.
    void Server::backfill_daemon_sidecars()
    {
        if (http_bind_.empty() || daemon_proxy_token_.empty())
        {
            return;
        }

        // The user-
        // profile sidecar `<kaarne_home_dir()>/daemon.json` (=
        // %USERPROFILE%\.kaarne\daemon.json), which a nested process whose
        // cwd is the profile (a root/no-repo session, a resume whose env
        // wasn't carried) reads as `./.kaarne/daemon.json`. It belongs to no
        // session row, no project root and no worktree, so none of the
        // phases below ever reach it -- it survived daemon restarts carrying
        // whatever a previous (even a TEST) daemon last wrote. The daemon is
        // its only legitimate author: fully overwritten (no merge) with THIS
        // boot's own url/token, unconditionally, at every boot.
        {
            const auto home_dir = Orchestrator::kaarne_home_dir();
            if (auto home_sidecar = write_home_daemon_sidecar(home_dir, http_bind_, daemon_proxy_token_); !home_sidecar)
            {
                write_lifecycle_log("daemon-sidecar home refresh FAILED path=" + utf8_string(home_dir / "daemon.json") + ": " + home_sidecar.error());
            }
            else
            {
                write_lifecycle_log("daemon-sidecar home refreshed path=" + utf8_string(home_dir / "daemon.json"));
            }
        }

        // A daemon started with an
        // explicit KAARNE_HOME (a scratch/private home -- `kaarne --detach`
        // from an agent session or a test) is not the machine's daemon. It
        // inherits KAARNE_PROJECT_ROOT, KAARNE_WORKTREES_ROOT and possibly the
        // live DB from its shell, and Phases 1-3 below would rewrite every
        // running session's, the primary checkout's and every worktree's
        // daemon.json with its own url/token -- which its own --stop never
        // restores. So it writes its home sidecar (Phase 0) and nothing else.
        // Keyed on the ENVIRONMENT variable, never kaarne_home_dir()'s default
        // (%USERPROFILE%\.kaarne): the production daemon (scripts/dev/run-live-server.bat)
        // never sets KAARNE_HOME and keeps all four phases; so does a KAARNE_HOME
        // that merely names the default home (explicit_private_kaarne_home,
        // LogPath.hpp).
        if (kaarne::explicit_private_kaarne_home())
        {
            write_lifecycle_log("daemon-sidecar-backfill skipped phases 1-3: KAARNE_HOME set");
            return;
        }

        Storage::AgentSessionFilter filter;
        filter.status = "running";
        filter.include_quick = true;
        auto rows = Storage::list_agent_sessions_for_workspaces(db(), std::nullopt, filter);
        if (!rows)
        {
            write_lifecycle_log("daemon-sidecar-backfill: list_agent_sessions_for_workspaces failed: " + rows.error().message);
            return;
        }
        std::size_t written = 0;
        std::size_t skipped = 0;
        for (const auto& row : *rows)
        {
            if (row.working_dir.empty())
            {
                continue;
            }
            std::error_code exists_ec;
            if (!std::filesystem::is_directory(path_from_utf8(row.working_dir), exists_ec) || exists_ec)
            {
                ++skipped;
                continue;
            }
            if (auto sidecar = write_daemon_sidecar(row.working_dir, http_bind_, daemon_proxy_token_); !sidecar)
            {
                write_lifecycle_log(
                    "daemon-sidecar-backfill: write_daemon_sidecar failed for session=" + row.session_id + " dir=" + row.working_dir +
                    ": " + sidecar.error());
                continue;
            }
            ++written;
        }
        write_lifecycle_log(
            "daemon-sidecar-backfill written=" + std::to_string(written) + " skipped_missing_dir=" + std::to_string(skipped) +
            " total_running=" + std::to_string(rows->size()));

        // The daemon's own project root. A
        // missing/unset KAARNE_PROJECT_ROOT, or one that doesn't resolve to
        // a real directory, is a silent no-op — same convention
        // Server.cpp's own `!own_agent_session_id_env` block already
        // follows for this exact env var.
        std::size_t written_roots = 0;
        if (auto project_root = brand_env("PROJECT_ROOT"); project_root && !project_root->empty())
        {
            std::error_code root_exists_ec;
            if (std::filesystem::is_directory(path_from_utf8(*project_root), root_exists_ec) && !root_exists_ec)
            {
                if (auto sidecar = write_daemon_sidecar(*project_root, http_bind_, daemon_proxy_token_); !sidecar)
                {
                    write_lifecycle_log(
                        "daemon-sidecar-backfill: write_daemon_sidecar failed for project-root dir=" + *project_root + ": " +
                        sidecar.error());
                }
                else
                {
                    ++written_roots;
                }
            }
        }

        // Every already-provisioned worktree
        // under central_worktrees_root() — see this function's own header
        // comment above for the full "why" and the bounded-walk shape.
        std::size_t written_worktrees = 0;
        std::error_code worktrees_root_ec;
        const auto worktrees_root = Orchestrator::central_worktrees_root();
        if (std::filesystem::is_directory(worktrees_root, worktrees_root_ec) && !worktrees_root_ec)
        {
            std::error_code repo_iter_ec;
            for (const auto& repo_entry : std::filesystem::directory_iterator(worktrees_root, repo_iter_ec))
            {
                if (repo_iter_ec)
                {
                    break;
                }
                std::error_code repo_is_dir_ec;
                if (!repo_entry.is_directory(repo_is_dir_ec) || repo_is_dir_ec)
                {
                    continue;
                }
                std::error_code wt_iter_ec;
                for (const auto& wt_entry : std::filesystem::directory_iterator(repo_entry.path(), wt_iter_ec))
                {
                    if (wt_iter_ec)
                    {
                        break;
                    }
                    std::error_code wt_is_dir_ec;
                    if (!wt_entry.is_directory(wt_is_dir_ec) || wt_is_dir_ec)
                    {
                        continue;
                    }
                    const std::filesystem::path worktree_path = wt_entry.path();
                    std::error_code has_new_ec;
                    const bool has_new_dir = std::filesystem::is_directory(worktree_path / std::filesystem::path(Brand::kHomeDirName), has_new_ec) && !has_new_ec;
                    if (!has_new_dir) // only the .kaarne folder is looked at
                    {
                        continue; // never seen a session/init before -- nothing to refresh
                    }
                    if (!Orchestrator::is_kaarne_provisioned_linked_worktree(worktree_path))
                    {
                        continue; // not a Kaarne-provisioned linked worktree -- never touched
                    }
                    if (auto sidecar = write_daemon_sidecar(utf8_string(worktree_path), http_bind_, daemon_proxy_token_); !sidecar)
                    {
                        write_lifecycle_log(
                            "daemon-sidecar-backfill: write_daemon_sidecar failed for worktree dir=" + utf8_string(worktree_path) +
                            ": " + sidecar.error());
                        continue;
                    }
                    ++written_worktrees;
                }
            }
        }
        write_lifecycle_log(
            "daemon-sidecar-backfill-roots written_project_root=" + std::to_string(written_roots) +
            " written_worktrees=" + std::to_string(written_worktrees));
    }

    // The two addresses run_http records right
    // after a successful bind -- see http_bind_/http_listen_url_ in
    // Server.hpp. A member of its own so a test can
    // assert the wildcard mapping on a Server without opening a real
    // 0.0.0.0 listener.
    void Server::record_http_addresses(std::string_view bind_address, int bound_port)
    {
        http_listen_url_ = "http://" + std::string(bind_address) + ":" + std::to_string(bound_port);
        http_bind_ = "http://" + kaarne::local_client_host_for_bind(bind_address) + ":" + std::to_string(bound_port);
    }

    int Server::run_http(
        std::string_view bind_address,
        int port,
        std::stop_token stop_token,
        const std::function<void(int)>& on_bound)
    {
        httplib::Server http;
        // Every route is registered through `routes`, which forwards to `http` and
        // records {method, pattern} -- never `http.Get/Post/...` directly, or the route is missing from
        // http_route_table() and docs/api/routes.txt.
        RouteRecorder routes(http);

        // The LAN scope, resolved once per
        // listener -- set_lan_scope's value, else KAARNE_LAN_SCOPE. An unknown
        // value fails closed (main.cpp already refused to start on it; this
        // covers any other caller of run_http).
        if (lan_scope_override_)
        {
            lan_scope_ = *lan_scope_override_;
        }
        else if (auto scope = parse_lan_scope(kaarne::brand_env("LAN_SCOPE")); scope)
        {
            lan_scope_ = *scope;
        }
        else
        {
            ShutdownTrail::mark_stopped_line_written();
            write_lifecycle_log("stopped transport=http reason=bad_lan_scope (" + scope.error() + ")");
            return 1;
        }

        // The HTTP hardening trio: explicit rather
        // than relying on httplib's own defaults (100 MB / 5s) —
        // "load-bearing defaults" are a debt precisely because
        // relying on a vendored library's default is indistinguishable
        // from nobody having decided, until someone reads the vendored
        // source to check.
        http.set_payload_max_length(kMaxPayloadLength);
        http.set_read_timeout(kReadTimeoutSeconds, 0);

        // The pool (CountingTaskQueue's
        // own comment) and the keep-alive idle timeout, both explicit now.
        // 5 s is httplib's own default. It is named here because the
        // proxy client's reuse window is derived from it
        // (static_assert above the class).
        http.new_task_queue = [] {
            return new CountingTaskQueue(Storage::http_thread_pool_total(), Storage::http_thread_pool_max());
        };
        http.set_keep_alive_timeout(Orchestrator::kDaemonKeepAliveTimeoutSeconds);

        // Origin — the reading of the spec's MUST (DNS
        // rebinding protection), amended because Kaarne is browser-facing
        // now. A same-origin fetch sends an Origin header on every non-GET
        // (that's the fetch spec, not CORS kicking in), so the SPA's own
        // mutations — and the Tauri shell's, which loads the same pages
        // from the same origin — arrive with Origin present and legitimate.
        // Same-origin (Origin's host:port == the Host header) -> allow;
        // anything else -> 403, which is still exactly the DNS-rebinding
        // defense: a rebound attacker page's Origin is the attacker's site,
        // never this server's own name. No cross-origin allow-list — the
        // SPA is same-origin by construction and nothing
        // else is invited.
        // http_in_flight_ counts from here —
        // set_pre_routing_handler is the earliest hook httplib calls for
        // EVERY request (before route matching, before auth), so this is
        // "one more request is now being worked by SOME worker thread,"
        // matched by the set_logger decrement below, which httplib calls
        // for every response regardless of how it was produced (an early
        // 401/403 here or in set_pre_request_handler, a route handler, a
        // 404 — output_log/write_response_core runs on all of them; see
        // Storage::http_thread_pool_total()'s own LockTrace.hpp comment
        // for why this hand-rolled counter exists instead of asking
        // httplib for its own occupancy: the vendored ThreadPool exposes
        // none).
        http.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
            http_in_flight_->fetch_add(1, std::memory_order_relaxed);
            FreezeSignals::http_request_started();
            res.set_header(kRoutedMarkerHeader, "1"); // See the post-routing hook below

            // /content-view/ is not checked. Its frame is sandboxed, so
            // the page's own font loads (CORS mode) carry `Origin: null` and would all be refused here;
            // the route reads only, its view id is the permission, and it answers every refusal with its
            // own 404 and header set (ContentRoutes.hpp "VIEWS"); a wrong method, or a GET with a body, is
            // refused below before its body is read.
            if (req.has_header("Origin") && !req.path.starts_with("/content-view/"))
            {
                const std::string origin = req.get_header_value("Origin");
                const std::string host = req.get_header_value("Host");
                if (host.empty() || (origin != "http://" + host && origin != "https://" + host))
                {
                    res.status = 403;
                    return httplib::Server::HandlerResponse::Handled;
                }
            }
            // scope `mobile`
            // refuses a NON-loopback peer before route matching unless the
            // request could be allowed with the most a phone can carry (a
            // device token) -- /mcp, /v1, /internal, a non-GET outside /api
            // and every /api route off the allowlist end here. An /api route
            // ON the allowlist is re-checked with the actual credential in
            // the pre-request gate below, after authentication.
            if (lan_scope_ == LanScope::Mobile && !kaarne::is_loopback_peer(peer_address(req))
                && !lan_request_allowed(false, req.method, req.path, LanCredential::Device))
            {
                refuse_lan_scope(req, res, "unknown");
                return httplib::Server::HandlerResponse::Handled;
            }
            // /content-view/ needs no token and skips the Origin check
            // above, so anything but a body-less GET is refused HERE, before httplib reads its body (it
            // reads a POST/PUT/PATCH/DELETE body up to kMaxPayloadLength once a route matches), with the
            // route's own 404 and header set. No lock, no view lookup.
            if (content_view_refused_before_body(req))
            {
                write_content_view_refusal(req, res);
                return httplib::Server::HandlerResponse::Handled;
            }
            // Every other request under /content-view/ (a body-less GET) is the view
            // route's, answered HERE -- httplib consults the static mount at "/" right after this hook and before any
            // route, so a file or folder under <web root>/content-view/ would otherwise be answered by the mount
            // (served same-origin, or a 301 / 403 of its own). With no handler registered, the route's own 404.
            if (req.path.starts_with(kContentViewPrefix))
            {
                if (content_view_handler_)
                {
                    content_view_handler_(req, res);
                }
                else
                {
                    write_content_view_refusal(req, res);
                }
                return httplib::Server::HandlerResponse::Handled;
            }
            return httplib::Server::HandlerResponse::Unhandled;
        });

        // Paired decrement — see the increment's own comment just above.
        http.set_logger([this](const httplib::Request&, const httplib::Response&) {
            http_in_flight_->fetch_sub(1, std::memory_order_relaxed);
            FreezeSignals::http_request_done();
        });

        // Drain a small unread body
        // before an early answer closes the connection — see
        // kEarlyResponseDrainMaxBytes. httplib calls this once per response,
        // before it writes the status line and headers.
        http.set_post_routing_handler([](const httplib::Request& req, httplib::Response& res) {
            // Every answer to a /content-view/ target carries the view
            // header set -- httplib's own 400/414 (written before routing, so ahead of the marker check)
            // and a static-mount file included; the route's own answers already do.
            ensure_content_view_headers(req, res);
            if (!res.has_header(kRoutedMarkerHeader))
            {
                return;
            }
            res.headers.erase(kRoutedMarkerHeader);
            if (early_response_should_drain_body(req, res))
            {
                res.headers.erase("Connection");
            }
        });

        // Bearer-token auth, moved from inside the
        // POST /mcp handler: set_pre_request_handler
        // runs after route matching but BEFORE the body is read into
        // memory (verified in the vendored httplib.h's dispatch_request —
        // see the comment right above the pre_request_handler_ call there).
        // An unauthenticated caller's request body is now never buffered
        // at all, not just never acted on — owed
        // once ingest made large uploads a real (not hypothetical)
        // request-size regime. Scoped to POST /mcp and every
        // ingest route: GET /healthz stays intentionally open
        // and GET /mcp's 405 needs no identity to return.
        // Ingest routes need the same auth-before-body-read property /mcp
        // does — negotiate's manifest and a blob's raw body are exactly
        // the kind of payload this hook exists to gate before buffering.
        //
        // `gate` below is the
        // bearer-token check for /mcp and the ingest routes plus, on the /api principal/device path, the LAN
        // scope's credential re-check, the per-device budget and the one-
        // working-Ask-AI-chat-per-device rule. The handler around it adds
        // the token lockout for NON-loopback peers: a locked-out address is
        // refused (429) on every token-checked route before any lookup, and
        // every 401 answered to a request that carried an Authorization
        // header counts toward the lockout.
        const auto gate = [this](const httplib::Request& req, httplib::Response& res, bool peer_loopback) {
            // /api/* joins /mcp and the ingest routes behind
            // this gate — every method, since the dashboard mutates via
            // POST/PATCH/PUT — but with the browser-shaped error bodies and
            // the no_principals bootstrap signal authenticate_api_bearer
            // carries (defined in ApiRoutes.cpp). Static assets under the
            // mount below stay public by construction: their paths never
            // start with /api/.
            if (req.path.starts_with("/api/"))
            {
                // Carved out first, ahead of even
                // the runner-bearer paths below — GET /api/version is
                // public/unauthenticated by design (same posture as
                // /healthz), and must reach the desktop shell
                // with no DB read at all; authenticate_api_bearer touches
                // db() (its no_principals bootstrap check), which is
                // exactly the cost this route exists to avoid. The handler
                // itself (registered next to /healthz above) never calls
                // db() or takes dispatch_mutex_ either.
                if (req.path == "/api/version")
                {
                    return httplib::Server::HandlerResponse::Unhandled;
                }
                // The phone's pairing call is the
                // one /api route a caller makes BEFORE it holds any token --
                // the pairing code in its body is the credential, checked by
                // the handler itself (DeviceRoutes.cpp).
                if (req.method == "POST" && req.path == "/api/devices/pair")
                {
                    return httplib::Server::HandlerResponse::Unhandled;
                }
                // Carved out BEFORE the blanket
                // principal gate below — see authenticate_runner_bearer's
                // own comment for why this is the one /api/ path that
                // needs a different scheme entirely, not an exception to
                // needing one at all. The transcript relay
                // is a second such path — POST /api/agent-sessions/:id/
                // relay, one per session id, hence a suffix check rather
                // than the single-literal check the first path needed.
                // Offline reconciliation is a third,
                // literal one: POST /api/runners/me/reconcile. A fourth:
                // POST /api/runners/me/model-host-
                // status, a model host's own status report.
                if (req.path == "/api/runners/me/commands" || req.path == "/api/runners/me/reconcile" ||
                    req.path == "/api/runners/me/model-host-status" ||
                    (req.method == "POST" && req.path.starts_with("/api/agent-sessions/") && req.path.ends_with("/relay")))
                {
                    if (!authenticate_runner_bearer(req, res))
                    {
                        // A paired phone's token here is outside
                        // its allowlist -- 403 device_scope like every other
                        // refused route, not the runner 401.
                        (void)refuse_device_token_on_runner_route(req, res);
                        return httplib::Server::HandlerResponse::Handled;
                    }
                    return httplib::Server::HandlerResponse::Unhandled;
                }
                const auto principal = authenticate_api_bearer(db(), req, res);
                if (!principal)
                {
                    return httplib::Server::HandlerResponse::Handled;
                }
                // scope `mobile`, non-loopback peer -- the
                // pre-routing check let this through as "allowed with a
                // device token"; a principal token is refused here.
                if (lan_scope_ == LanScope::Mobile && !peer_loopback
                    && !lan_request_allowed(false, req.method, req.path, principal->device ? LanCredential::Device : LanCredential::Principal))
                {
                    refuse_lan_scope(req, res, principal->slug);
                    return httplib::Server::HandlerResponse::Handled;
                }
                if (principal->device && (!admit_device_request(*principal, res) || refuse_busy_ask_ai(*principal, req, res)))
                {
                    return httplib::Server::HandlerResponse::Handled;
                }
                return httplib::Server::HandlerResponse::Unhandled;
            }
            if (req.method != "POST" || (req.path != "/mcp" && !req.path.starts_with("/v1/ingest/")))
            {
                return httplib::Server::HandlerResponse::Unhandled;
            }
            if (!authenticate_bearer(req, res))
            {
                if (req.path.starts_with("/v1/ingest/"))
                {
                    // Advise-only: the ingest check's own
                    // 401 gains the build-mismatch sentence too (fires at once).
                    const ClientMismatchAdvisor<httplib::Request, httplib::Response> client_advice(ClientChannel::Ingest, req, res);
                }
                return httplib::Server::HandlerResponse::Handled;
            }
            return httplib::Server::HandlerResponse::Unhandled;
        };
        http.set_pre_request_handler([this, gate](const httplib::Request& req, httplib::Response& res) {
            const std::string peer = peer_address(req);
            if (kaarne::is_loopback_peer(peer))
            {
                return gate(req, res, true);
            }
            const bool api = req.path.starts_with("/api/");
            const bool token_checked = api
                ? !(req.path == "/api/version" || (req.method == "POST" && req.path == "/api/devices/pair"))
                : (req.method == "POST" && (req.path == "/mcp" || req.path.starts_with("/v1/ingest/")));
            if (!token_checked)
            {
                return gate(req, res, false);
            }
            if (refuse_token_lockout(res, peer, api))
            {
                return httplib::Server::HandlerResponse::Handled;
            }
            const auto outcome = gate(req, res, false);
            if (res.status == 401 && req.has_header("Authorization"))
            {
                note_bad_token(peer);
            }
            return outcome;
        });

        // Unauthenticated by design — the NAS's own
        // container health check needs to reach this without a token that
        // doesn't exist yet in this step anyway.
        routes.Get("/healthz", [](const httplib::Request&, httplib::Response& res) {
            res.status = 200;
            res.set_content("ok", "text/plain");
        });

        // Same open-by-design posture as
        // /healthz just above and NOT folded into its
        // body: the desktop shell needs to read this before
        // it holds a token at all, so it cannot sit behind authed() (the
        // /api/* pre-request gate above only fires for paths starting
        // "/api/" anyway — this route is deliberately NOT under /api/*
        // for that same reason). No DB access, no dispatch_mutex_ — only
        // the compiled-in version string and web_version_json()'s own
        // independently-locked, rate-limited directory scan (Server.hpp).
        // `schema` is omitted rather than included as null: Storage::
        // database_status needs a real DB read, which is exactly the cost
        // this route exists to avoid — /api/status (authed, ApiRoutes.cpp)
        // is still the place to learn the schema version. A 404 here (an
        // older server, or the mock harness) is itself part of the
        // contract downstream code relies on: it means
        // "unknown version" to the shell, not "web-less".
        routes.Get("/api/version", [this](const httplib::Request&, httplib::Response& res) {
            // `pid` identifies the
            // PROCESS that answered. `kaarne --detach` reads it (no token
            // needed) to report "already running (pid N)", and the startup
            // identity self-check (main.cpp) compares it to its own pid to
            // catch a second process answering on this port.
            //
            // Also the daemon's build identity
            // — commit, dirty, buildTime, schemaVersion (compile-time), and
            // startedAt — all process-local, so this route stays DB-free.
            // `ping` (nested or not) reads the daemon's half of its answer
            // from here, and the dashboard footer shows it. There is no
            // /api/health route: /healthz stays the bare "ok" container
            // probe, and this public route is the identity surface (plus
            // the `health` section below).
            auto body = local_identity_json();
            body["web"] = web_version_json();
            // The daemon's own job-object facts (cached at first use), read by
            // `kaarne doctor`'s daemon_job check.
            body["job"] = daemon_job_json(this_process_job_facts());
            // The hang watchdog's verdict --
            // stalled periodic threads / over-budget slow-io spans / leads
            // with no successor. In-memory (Storage::hang_health()), so this
            // route stays DB-free; `ok:true` with empty lists = healthy.
            body["health"] = hang_health_json();
            // Own-client handshake: the two hand-bumped
            // protocol numbers Kaarne's own clients send in
            // X-Kaarne-Client-Protocol (BuildInfo.hpp). Additive keys.
            body["internalProtocol"] = kInternalProtocol;
            body["runnerProtocol"] = kRunnerProtocol;
            res.set_content(body.dump(), "application/json");
        });

        // Spec-permitted (2025-06-18 transports page): a server that
        // doesn't offer an SSE stream at the MCP endpoint returns 405 to
        // GET rather than upgrading. Kaarne is stateless by construction
        // and doesn't stream — this is the honest answer,
        // not a stub.
        routes.Get("/mcp", [](const httplib::Request&, httplib::Response& res) { res.status = 405; });

        routes.Post("/mcp", [this](const httplib::Request& req, httplib::Response& res) {
            // Re-checked here (not just trusted from the pre-request
            // handler above) because that call's only reachable outcome
            // for a caller that gets this far was "authenticated" — but
            // this is the call site that actually needs the
            // AuthenticatedPrincipal value itself, and httplib::Request has
            // no generic slot to carry one down from the earlier callback
            // (see authenticate_bearer's own comment). Defensive against a
            // token being revoked in the narrow window between the two
            // calls, too, not purely mechanical.
            auto authed = authenticate_bearer(req, res);
            if (!authed)
            {
                return;
            }
            // *authed (Storage::AuthenticatedPrincipal) is the "already-
            // authenticated principal that currently goes nowhere" —
            // CallContext is where it finally goes: built
            // here, once, right after the token check above succeeds, and
            // threaded through dispatch() to every tool handler. Role
            // enforcement, memory visibility/authorship, and workspace-
            // scoped repo resolution are what actually
            // reads it — this call site itself doesn't interpret it.
            const CallContext context{.principal = *authed, .transport = CallContext::Transport::Http};

            // "the client MUST include the MCP-Protocol-Version header on
            // all subsequent requests... If the server receives a request
            // with an invalid or unsupported MCP-Protocol-Version, it MUST
            // respond with 400." Not required on request #1 (there's
            // nothing to have negotiated yet) — enforced only when present
            // and wrong, which covers both cases without an initialize-vs-
            // not distinction this handler has no state to make anyway
            // (Kaarne is stateless per request, same as the stdio loop).
            if (const auto version = req.get_header_value("MCP-Protocol-Version");
                !version.empty() && version != kProtocolVersion)
            {
                res.status = 400;
                res.set_content(
                    nlohmann::json{{"error", "unsupported MCP-Protocol-Version: " + version}}.dump(), "application/json");
                return;
            }

            auto request = Request::parse(req.body);
            if (!request)
            {
                // No id is known this early — same convention run()'s
                // stdio loop uses for a parse failure.
                const Response response = Response::failure(nlohmann::json(nullptr), request.error());
                res.set_content(response.to_json().dump(), "application/json");
                return;
            }

            auto response = dispatch(*request, context);
            if (!response.has_value())
            {
                // A notification (or a pure "initialized" ack): "the server
                // MUST return HTTP 202 Accepted with no body" — 07's
                // std::optional<Response> return-nullopt convention maps
                // onto this exactly.
                res.status = 202;
                return;
            }
            // The role check (Server.cpp's enforce_role)
            // returns a JSON-RPC error either way, same as every other
            // tools/call failure — this is the one spot that also carries
            // real HTTP semantics, so it's the one JSON-RPC error code
            // this handler inspects rather than leaving every response at
            // the default 200.
            if (response->error && response->error->code == ErrorCode::Forbidden)
            {
                res.status = 403;
            }
            res.set_content(response->to_json().dump(), "application/json");
        });

        // The ingest routes — plain REST, not JSON-RPC (see
        // write_ingest_error above). Auth already ran in the
        // pre_request_handler above; re-derived here the same way /mcp's
        // own handler does, for the same reason (no per-request slot to
        // carry an AuthenticatedPrincipal between the two callbacks).
        //
        // Routing map: a real upload spans
        // five directories with no single file that says so —
        //   HttpServer.cpp (here) — the three routes below
        //   -> Server.cpp — handle_ingest_negotiate/_blob/_commit, the
        //      actual REST logic (session lifecycle, blob dedup, enqueuing
        //      the commit job)
        //   -> Sessions/IngestSessionRegistry.{hpp,cpp} — the session a
        //      negotiate call mints and blob/commit look up by id
        //   -> Storage/BlobStore.{hpp,cpp} — content-addressed blob
        //      storage the blob route writes into
        //   -> Indexing/RemoteIngestJob.{hpp,cpp} — plan_remote_ingest/
        //      run_remote_ingest, the background worker commit enqueues
        // This comment is the map; it doesn't move the code closer together.
        routes.Post("/v1/ingest/negotiate", [this](const httplib::Request& req, httplib::Response& res) {
            // Own-client handshake, ADVISE-ONLY: a 4xx to a
            // caller whose X-Kaarne-Client-Protocol differs from kRunnerProtocol
            // gains one sentence; nothing else changes (BuildInfo.hpp).
            const ClientMismatchAdvisor<httplib::Request, httplib::Response> client_advice(ClientChannel::Ingest, req, res);
            auto authed = authenticate_bearer(req, res);
            if (!authed)
            {
                return;
            }
            const CallContext context{.principal = *authed, .transport = CallContext::Transport::Http};

            auto body = nlohmann::json::parse(req.body, nullptr, false);
            if (body.is_discarded())
            {
                res.status = 400;
                res.set_content(nlohmann::json{{"error", "request body is not valid JSON"}}.dump(), "application/json");
                return;
            }

            // ingest_db_ when it exists
            // (see its own Server.hpp comment for why a second connection
            // to the SAME file is safe here) — no dispatch_mutex_ needed,
            // this connection is never touched anywhere else. Falls back
            // to db() under dispatch_mutex_ for the call's whole duration
            // otherwise (":memory:" only, in practice — every real
            // deployment gets a real ingest_db_). Same fallback shape
            // repeated at the blob/commit routes below.
            auto result = ingest_db_ ? handle_ingest_negotiate(*ingest_db_, body, context) : [&] {
                const ScopedMutexHoldTimer db_lock(
                    *dispatch_mutex_, "HTTP /v1/ingest/negotiate (db() fallback)", dispatch_holder_.get());
                return handle_ingest_negotiate(db(), body, context);
            }();
            if (!result)
            {
                write_ingest_error(res, result.error());
                return;
            }
            res.set_content(result->dump(), "application/json");
        });

        // `:sessionId`/`:blobId` — httplib's path-param matcher, populating
        // req.path_params (verified in the vendored header: PathParamsMatcher,
        // not a hand-rolled regex split). The raw body IS the blob's bytes —
        // no JSON envelope, no base64.
        routes.Post("/v1/ingest/blob/:sessionId/:blobId", [this](const httplib::Request& req, httplib::Response& res) {
            // Own-client handshake, ADVISE-ONLY: a 4xx to a
            // caller whose X-Kaarne-Client-Protocol differs from kRunnerProtocol
            // gains one sentence; nothing else changes (BuildInfo.hpp).
            const ClientMismatchAdvisor<httplib::Request, httplib::Response> client_advice(ClientChannel::Ingest, req, res);
            auto authed = authenticate_bearer(req, res);
            if (!authed)
            {
                return;
            }
            const CallContext context{.principal = *authed, .transport = CallContext::Transport::Http};

            // Same ingest_db_-or-locked-db() fallback as
            // negotiate above — this is the one write among the three
            // (Storage::store_blob, wrapped in its own retry_on_busy
            // inside handle_ingest_blob), the actual slow-I/O case
            // ingest_db_ exists to keep off dispatch_mutex_.
            auto result = ingest_db_
                ? handle_ingest_blob(*ingest_db_, req.path_params.at("sessionId"), req.path_params.at("blobId"), req.body, context)
                : [&] {
                      const ScopedMutexHoldTimer db_lock(
                          *dispatch_mutex_, "HTTP /v1/ingest/blob (db() fallback)", dispatch_holder_.get());
                      return handle_ingest_blob(db(), req.path_params.at("sessionId"), req.path_params.at("blobId"), req.body, context);
                  }();
            if (!result)
            {
                write_ingest_error(res, result.error());
                return;
            }
            res.status = 200;
        });

        routes.Post("/v1/ingest/commit/:sessionId", [this](const httplib::Request& req, httplib::Response& res) {
            // Own-client handshake, ADVISE-ONLY: a 4xx to a
            // caller whose X-Kaarne-Client-Protocol differs from kRunnerProtocol
            // gains one sentence; nothing else changes (BuildInfo.hpp).
            const ClientMismatchAdvisor<httplib::Request, httplib::Response> client_advice(ClientChannel::Ingest, req, res);
            auto authed = authenticate_bearer(req, res);
            if (!authed)
            {
                return;
            }
            const CallContext context{.principal = *authed, .transport = CallContext::Transport::Http};

            // Same ingest_db_-or-locked-db() fallback as
            // negotiate/blob above. The heavy indexing work commit
            // enqueues (enqueue_ingest_job) always runs against db() under
            // dispatch_mutex_ regardless — see handle_ingest_commit's own
            // comment (Server.hpp) for why that background path is
            // unchanged/out of scope here.
            auto result = ingest_db_ ? handle_ingest_commit(*ingest_db_, req.path_params.at("sessionId"), context) : [&] {
                const ScopedMutexHoldTimer db_lock(
                    *dispatch_mutex_, "HTTP /v1/ingest/commit (db() fallback)", dispatch_holder_.get());
                return handle_ingest_commit(db(), req.path_params.at("sessionId"), context);
            }();
            if (!result)
            {
                write_ingest_error(res, result.error());
                return;
            }
            res.set_content(result->dump(), "application/json");
        });

        // The dashboard's JSON surface, one registration
        // call the same way Tools::register_all works for MCP tools; the
        // routes themselves live in ApiRoutes.cpp.
        register_api_routes(routes);
        // The phone channel's routes (pairing,
        // devices, the plan document, GET /m) -- DeviceRoutes.cpp.
        register_device_routes(routes);
        // The wake log and the Wake button's poke -- WakeRoutes.cpp.
        register_wake_routes(routes);
        // The complete table, before on_bound (http_route_table()).
        http_route_table_ = sorted_route_lines(routes.routes());

        // The SPA is served by this same
        // process, same port. KAARNE_WEB_ROOT overrides; then `web/` under the
        // working directory; then `web/` next to the running executable
        // (WebRoot.hpp). The mount is simply skipped when none
        // of the three exists, so
        // a web-less kaarned is still a fully working MCP/ingest server.
        // CSP moves from index.html's meta tag to a real response header
        // here — same policy string; the meta stays for
        // the standalone/mock harness, this header is authoritative when
        // served. script-src 'self' deliberately also permits a future
        // same-origin service worker (verified).
        //
        // Cache-Control: httplib's own
        // set_mount_point already sends ETag + Last-Modified, but with no
        // Cache-Control a browser/WebView2 applies HEURISTIC freshness
        // (roughly 10% of the file's own age since Last-Modified) and can
        // silently keep serving a stale cached module without ever
        // revalidating — e.g. a
        // renamed/deleted web/ module leaves a cached app.js importing the
        // old path, 404s, and the whole ES-module graph fails silently
        // before any top-level code runs — blank #app, no console error a
        // user would think to open. `no-cache` forces revalidation on
        // every load (If-None-Match -> a cheap 304 via the ETag httplib
        // already sends) without disabling the cache outright — deliberately
        // NOT `no-store`, which would also disable back/forward cache and
        // double every load's byte transfer for no correctness benefit.
        {
            // KAARNE_WEB_ROOT -> ./web -> <exe dir>/web (WebRoot.hpp); one log
            // line says which won, or names all three places when none exists.
            const WebRootResolution resolved_web = resolve_web_root_now();
            write_lifecycle_log(resolved_web.log_line);
            if (resolved_web.found)
            {
                http.set_mount_point("/", resolved_web.path,
                    {{"Content-Security-Policy",
                         "default-src 'self'; img-src 'self' data: blob:; frame-src 'self' blob:; media-src blob:; "
                         "object-src 'none'; style-src 'self'; script-src 'self'"},
                        {"Cache-Control", "no-cache"}});
            }
        }

        // Fires httplib::Server::stop() from whichever thread calls
        // request_stop() on stop_token's source — no polling thread
        // needed. A default-constructed (non-stoppable) stop_token, main's
        // normal case, means this callback can never fire, which is
        // correct: "run forever" is the production behavior.
        //
        // wait_until_ready() before stop() closes the same stop()-before-
        // listen race documented in memory_test.cpp's
        // RunningFakeGenerationServer: stop() is a no-op unless the
        // listener thread has already set is_running_ inside
        // listen_internal(), which doesn't happen until after bind (below)
        // and listen_after_bind() actually start. A stop request that
        // lands before either has run — e.g. a test fixture that binds
        // and tears down without ever making a request — would otherwise
        // silently no-op and hang the accept loop forever. wait_until_ready
        // spins on is_running_ OR is_decommissioned, and a failed bind
        // sets is_decommissioned synchronously, so this can't hang even if
        // bind itself fails.
        const std::stop_callback stop_on_request(stop_token, [&http]() {
            http.wait_until_ready();
            http.stop();
        });

        // bind_to_any_port (port == 0, "give me whatever's free" — how
        // tests avoid hardcoding a port that might already be in use)
        // returns the actual port; bind_to_port (an explicit port, main.cpp's
        // real usage) only reports success/failure, so the "bound" port is
        // just the one the caller already named.
        // An EXCLUSIVE listener.
        // httplib's default_socket_options sets SO_REUSEADDR on Windows,
        // and two SO_REUSEADDR listeners on one address both bind (shown
        // with a scratch winsock program: "REUSEADDR then REUSEADDR:
        // OK(DOUBLE-BIND)"). That is how two daemons can serve one port.
        // With SO_EXCLUSIVEADDRUSE a second bind fails
        // (WSAEADDRINUSE / WSAEACCES) whatever the other socket set, and
        // takes the bind_error path below. It does not delay a restart:
        // an exclusive rebind right after server-side TIME_WAIT
        // connections succeeds (same experiment, and the
        // "rebinds immediately" half of its unit test).
        // Elsewhere: plain SO_REUSEADDR, never httplib's SO_REUSEPORT,
        // which lets two Linux listeners share a port just the same.
        http.set_socket_options(listener_socket_options);
        int bound_port = port;
        bool bound = false;
        if (port == 0)
        {
            bound_port = http.bind_to_any_port(std::string(bind_address));
            bound = bound_port > 0;
        }
        else
        {
            bound = http.bind_to_port(std::string(bind_address), port);
        }
        if (!bound)
        {
            // Not a silent `return 1`: a daemon whose port was taken
            // would exit with nothing at all in server.log.
            ShutdownTrail::mark_stopped_line_written();
            write_lifecycle_log("stopped transport=http reason=bind_error bind=" + std::string(bind_address) + ":" + std::to_string(port));
            return 1;
        }
        // /api/status's `bind` field — written after a
        // successful bind (so port 0 has resolved to the real port) and
        // before listen_after_bind() starts serving, which is what makes
        // the unlocked read in the status handler safe: every request
        // happens-after this line via the accept itself.
        //
        // http_bind_ is what local clients are
        // handed (see its Server.hpp comment) -- loopback for a wildcard
        // bind; http_listen_url_ is the real bind, for /api/status.
        record_http_addresses(bind_address, bound_port);
        write_lifecycle_log("started transport=http bind=" + http_listen_url_
            + (http_bind_ != http_listen_url_ ? " localClients=" + http_bind_ : std::string())
            + (lan_scope_ == LanScope::Mobile ? " lanScope=mobile" : std::string()));
        // First point both http_bind_ (just
        // above) and daemon_proxy_token_ (create(), earlier) are known
        // together; see backfill_daemon_sidecars' own comment.
        backfill_daemon_sidecars();
#ifdef _WIN32
        // See interrupt_helper_line_for_self()'s own comment above:
        // logged unconditionally (present AND missing) rather than only on
        // failure, so a healthy "present" line is there to confirm the
        // check itself ran, not just silence that could mean either thing.
        write_lifecycle_log(interrupt_helper_line_for_self());
#endif
        // started here (not create()): this is the first
        // point guaranteed to run from Server's own final, never-moved-
        // again address (see ensure_transcript_drain_started's own
        // comment in Server.hpp). Idempotent against the stdio path's own
        // identical call in Server::run() — main.cpp only ever calls one
        // of the two, but nothing here assumes that.
        ensure_transcript_drain_started();
        // The startup resume
        // (Server.hpp's startup_resume_thread_) -- here, after bind (http_bind_
        // and the daemon token feed each respawn's sidecar), with the drain
        // running and from the final address. Paced, background; a no-op when
        // the startup reconcile chose nothing to resume.
        start_startup_resumes();
        if (on_bound)
        {
            on_bound(bound_port);
        }

        // The connect-health probe loop
        // (probe_http_connection's own comment, Server.hpp). Its own
        // thread, so a probe blocked for its whole timeout never delays the
        // hang watchdog. Silent while healthy. A failed or slow probe writes
        // ONE server.log line per kHttpConnectProbeLogInterval, carrying a
        // count of the lines it suppressed. A wildcard bind is probed via
        // loopback. Declared here, after bind, and joined when run_http
        // returns (its stop_token is requested by the jthread destructor,
        // and the wait below wakes on it at once).
        const std::string probe_host = kaarne::local_client_host_for_bind(bind_address);
        std::jthread connect_probe([probe_host, bound_port](std::stop_token probe_stop) {
            std::mutex wait_mutex;
            std::condition_variable_any wake;
            std::optional<std::chrono::steady_clock::time_point> last_logged;
            int suppressed = 0;
            while (!probe_stop.stop_requested())
            {
                {
                    std::unique_lock lock(wait_mutex);
                    (void)wake.wait_for(lock, probe_stop, http_connect_probe_interval(), [] { return false; });
                }
                if (probe_stop.stop_requested())
                {
                    break;
                }
                const auto result = probe_http_connection(probe_host, bound_port, kHttpConnectProbeTimeout);
                const bool failed = !result.tcp_ok || !result.http_ok;
                const bool slow = result.connect_ms > kHttpConnectProbeSlowConnectMs || result.http_ms > kHttpConnectProbeSlowHttpMs;
                if (!failed && !slow)
                {
                    continue;
                }
                const auto now = std::chrono::steady_clock::now();
                if (last_logged && now - *last_logged < kHttpConnectProbeLogInterval)
                {
                    ++suppressed;
                    continue;
                }
                write_lifecycle_log(std::string("http-connect-probe ") + (failed ? "FAILED" : "SLOW") + " target=" + probe_host + ":"
                    + std::to_string(bound_port) + " " + describe_probe(result) + " suppressed=" + std::to_string(suppressed));
                last_logged = now;
                suppressed = 0;
            }
        });

        // listen_after_bind() blocks until httplib::Server::stop() fires
        // (the stop_callback above, itself driven by stop_token — a clean,
        // requested shutdown) or a socket-level failure ends the accept
        // loop on its own; true/false here is the only signal this layer
        // has to tell the two apart, so that's what the log line reports.
        // An abrupt kill (taskkill, SIGKILL) never reaches this line
        // either, same documented gap as the stdio path in Server.cpp.
        const bool listened_cleanly = http.listen_after_bind();
        // A requested stop now says
        // WHO requested it — main.cpp's console-ctrl handler records
        // ctrl-c/ctrl-break/ctrl-close/logoff/system-shutdown before it
        // fires the stop_token. "clean_shutdown" stays the reason when
        // nothing recorded one (an in-process caller's own stop_token).
        // This is the ONE stopped line per process; main.cpp's fallback
        // writers (CTRL_CLOSE deadline, crash handlers) check the flag
        // marked here before writing their own.
        const char* recorded = ShutdownTrail::stop_reason();
        const std::string reason = !listened_cleanly ? "listen_error" : (recorded != nullptr ? recorded : "clean_shutdown");
        ShutdownTrail::mark_stopped_line_written();
        write_lifecycle_log("stopped transport=http reason=" + reason);
        return listened_cleanly ? 0 : 1;
    }
} // namespace kaarne::Mcp
