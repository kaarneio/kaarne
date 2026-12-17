// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The build identity of
// THIS binary plus the identity of THIS process, in one place. Everything
// here is compile-time or process-local -- no DB, no filesystem, no network --
// so `ping`, GET /api/version and `kaarne --version` can all answer cheaply.
//
// The commit / dirty / buildTime constants come from the generated header
// kaarne/BuildInfoGenerated.hpp (Cmake/KaarneGenBuildInfo.cmake), included only
// by BuildInfo.cpp so an identity change recompiles one translation unit.

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace kaarne
{
    struct BuildInfo
    {
        std::string_view version; // kaarne::kVersion, e.g. "0.3.0-dev"
        std::string_view commit; // git short sha, or "unknown" (no git / not a repository)
        bool dirty = false; // tracked files differed from HEAD when this identity was built
        std::string_view build_time; // UTC ISO-8601, fixed for a given (commit, dirty-fingerprint)
    };

    [[nodiscard]] const BuildInfo& build_info();

    // When this process started (namespace-scope static in BuildInfo.cpp,
    // initialised at load time -- close enough to process start for "up
    // since"), as a UTC ISO-8601 string with second precision.
    [[nodiscard]] std::chrono::system_clock::time_point process_started_at();
    [[nodiscard]] std::string process_started_at_iso();

    // {version, commit, dirty, buildTime, pid, schemaVersion, startedAt} for
    // THIS process. schemaVersion is the compile-time Storage::kSchemaVersion
    // (the schema this build expects), not a DB read.
    [[nodiscard]] nlohmann::json local_identity_json();

    // "kaarne 0.3.0-dev (<commit>, built <UTC ISO-8601 time>)"; a dirty build
    // reads "<commit>+dirty".
    [[nodiscard]] std::string version_line();

    // UTC ISO-8601 (second precision) for a system_clock time point; shared
    // by process_started_at_iso() so the two never format differently.
    [[nodiscard]] std::string to_iso_utc_seconds(std::chrono::system_clock::time_point time);

    // ------------------------------------------------------------------
    // The own-client handshake: Kaarne's own non-browser clients (a
    // session's nested kaarne.exe on /internal, the hook scripts, a runner, a
    // model host, kaarne-index) are routinely another build than the daemon.
    // Each sends two headers; the three daemon-side wrappers (daemon_authed,
    // runner_authed, the /v1/ingest check) read them.
    //
    // ADVISE-ONLY (the hard rule of this step): a mismatch alone refuses
    // nothing and changes no answer. Only a request that ALREADY ends in 4xx,
    // from a caller that sent a protocol number > 0 that differs from the
    // daemon's, gets one sentence appended to its error message; plus one
    // server.log line per caller build per hour. No header, a malformed one,
    // or 0 = today's behaviour exactly. Refusing on a mismatch is a separate,
    // later change.
    //
    // The numbers are bumped BY HAND when a body or meaning changes
    // incompatibly on that surface:
    //   kInternalProtocol -- the /internal/* routes (RegistryProxyClient, the
    //                        hook scripts: their literal is pinned to this
    //                        number by a test)
    //   kRunnerProtocol   -- /api/runners/me/*, the relay, and /v1/ingest/*
    //                        (the remote-machine clients: runner, model host,
    //                        kaarne-index)
    // Both are shown in GET /api/version (internalProtocol, runnerProtocol).
    inline constexpr int kInternalProtocol = 1;
    inline constexpr int kRunnerProtocol = 1;

    // Wire names: every writer sends these two, and the
    // daemon reads only these (ClientMismatchAdvisor below).
    inline constexpr const char* kClientBuildHeaderNew = "X-Kaarne-Client-Build";
    inline constexpr const char* kClientProtocolHeaderNew = "X-Kaarne-Client-Protocol";

    namespace detail
    {
        // Filled once, at static initialisation, by BuildInfo.cpp (so only in
        // a binary that links it: kaarne.exe, kaarne_tests). Header-inline so
        // kaarne_orchestrator / kaarne_model_host / kaarne-index can read it
        // without linking kaarne_mcp or including the generated identity
        // header (which would recompile them on every commit).
        inline std::atomic<const std::string*>& client_build_slot() noexcept
        {
            static std::atomic<const std::string*> slot{nullptr};
            return slot;
        }
    } // namespace detail

    // "<version>+<commit>" (a dirty build "<version>+<commit>+dirty") of THIS
    // binary -- the X-Kaarne-Client-Build value; `fallback` when this binary
    // does not link BuildInfo.cpp (kaarne-index).
    [[nodiscard]] inline std::string client_build_label(std::string_view fallback = "unknown")
    {
        const std::string* label = detail::client_build_slot().load(std::memory_order_acquire);
        return label ? *label : std::string(fallback);
    }

    // Which wrapper read the headers: picks the protocol number compared
    // against and the remedy the sentence names.
    enum class ClientChannel
    {
        Internal, // daemon_authed: /internal/*
        Runner, // runner_authed: /api/runners/me/*, the relay
        Ingest, // /v1/ingest/*
    };

    [[nodiscard]] int daemon_protocol_for(ClientChannel channel) noexcept;

    // The X-Kaarne-Client-Protocol value as a number: 0 when absent, empty,
    // not a plain decimal integer (surrounding blanks allowed), <= 0 or above
    // 1,000,000. Never throws.
    [[nodiscard]] int parse_client_protocol(std::string_view raw) noexcept;

    // The caller's build as it may appear in a message and a log line:
    // printable ASCII only (anything else becomes '?'), at most 64
    // characters, "unknown" when empty.
    [[nodiscard]] std::string sanitize_client_build(std::string_view raw);

    // "<version>+<commit>[+dirty]" of the daemon (this process).
    [[nodiscard]] std::string daemon_build_label();

    // The one sentence a mismatched 4xx gains: both builds, both protocol
    // numbers, and what to do (an older caller: restart the session /
    // upgrade the client; a newer one: the daemon is the old side).
    [[nodiscard]] std::string client_mismatch_sentence(
        ClientChannel channel, std::string_view client_build, int client_protocol, int daemon_protocol);

    // Appends " " + sentence to the message of a JSON error envelope --
    // {"error":{"message":"..."}} or {"error":"..."} (the ingest shape).
    // Any other body is left untouched. True when amended. Never throws.
    [[nodiscard]] bool append_sentence_to_error_body(std::string& body, std::string_view sentence) noexcept;

    // At most one log line per caller build per window (an hour in
    // production). Bounded: past `max_builds` remembered builds the table is
    // cleared, so a client cannot grow it without limit by varying its header.
    class ClientMismatchLogThrottle
    {
    public:
        using TimePoint = std::chrono::steady_clock::time_point; // passed in: the throttle never reads a clock itself

        explicit ClientMismatchLogThrottle(
            std::chrono::steady_clock::duration window = std::chrono::hours(1), std::size_t max_builds = 256)
            : window_(window), max_builds_(max_builds)
        {
        }
        [[nodiscard]] bool should_log(const std::string& build, TimePoint now);

    private:
        std::chrono::steady_clock::duration window_;
        std::size_t max_builds_;
        std::mutex mutex_;
        std::unordered_map<std::string, TimePoint> last_logged_;
    };

    // The server.log line for one mismatch (never a token or a body).
    [[nodiscard]] std::string client_mismatch_log_line(ClientChannel channel, std::string_view client_build, int client_protocol,
        int daemon_protocol, std::string_view path, int status);

    // The whole advise step for one answered request. On a mismatch (protocol
    // > 0 and != the daemon's): a 4xx `body` gains the sentence, and one
    // server.log line is written per caller build per hour (process-wide
    // throttle). Anything else: nothing at all. True when the body was
    // amended. Never throws.
    bool advise_client_mismatch(ClientChannel channel, std::string_view raw_build, std::string_view raw_protocol,
        std::string_view path, int status, std::string& body) noexcept;

    // The same step against an explicit daemon protocol number (the one
    // above passes daemon_protocol_for(channel)). Lets a test drive the
    // older-caller path while every number is still 1.
    bool advise_client_mismatch_against(ClientChannel channel, int daemon_protocol, std::string_view raw_build,
        std::string_view raw_protocol, std::string_view path, int status, std::string& body) noexcept;

    // RAII form for a route wrapper: declare it FIRST in the wrapper (before
    // any lock), so it runs after the handler and every early return, once
    // the wrapper's own locks are released. It reads two request headers
    // and, only on a mismatched 4xx, rewrites res.body. A template so this
    // header needs no httplib include. Never throws.
    template <class Request, class Response>
    class ClientMismatchAdvisor
    {
    public:
        ClientMismatchAdvisor(ClientChannel channel, const Request& req, Response& res) noexcept
            : channel_(channel), req_(req), res_(res)
        {
        }
        ClientMismatchAdvisor(const ClientMismatchAdvisor&) = delete;
        ClientMismatchAdvisor& operator=(const ClientMismatchAdvisor&) = delete;
        ClientMismatchAdvisor(ClientMismatchAdvisor&&) = delete;
        ClientMismatchAdvisor& operator=(ClientMismatchAdvisor&&) = delete;
        ~ClientMismatchAdvisor()
        {
            try
            {
                const std::string protocol = req_.get_header_value(kClientProtocolHeaderNew);
                if (protocol.empty())
                {
                    return; // no header: today's behaviour, not even a log line
                }
                (void)advise_client_mismatch(
                    channel_, req_.get_header_value(kClientBuildHeaderNew), protocol, req_.path, res_.status, res_.body);
            }
            catch (...)
            {
                // Advise-only: nothing here may change the answer.
            }
        }

    private:
        ClientChannel channel_;
        const Request& req_;
        Response& res_;
    };
} // namespace kaarne
