// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/RegistryProxyClient.hpp"
#include "kaarne/Orchestrator/ClockSeam.hpp" // keep-alive reuse window + connect backoff through the test-injectable clock

#include "kaarne/Env.hpp"
#include "kaarne/KaarneInitMcpJson.hpp"
#include "kaarne/Mcp/BuildInfo.hpp" // client_build_label, kInternalProtocol, the client headers (header-only use)
#include "kaarne/Utf8Path.hpp"

// Same MSVC /W4 C4127 workaround as every other httplib.h consumer in this
// codebase (Embedding/HttpProvider.cpp, Mcp/HttpServer.cpp, KaarneIndexRemote.
// cpp) — httplib's own `if (SOME_TIMEOUT_MACRO > 0)` pattern, not something a
// vendored header can be edited to avoid.
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace kaarne::Orchestrator
{
    namespace
    {
        // Every proxy call now carries, besides the bearer:
        // X-Kaarne-Caller-Session (this process's own KAARNE_AGENT_SESSION_ID,
        // when set) and X-Kaarne-Proxy-Attempt (1-based connect-retry
        // attempt). The writers send the X-Kaarne-* names
        // only. They let the daemon's own request log (ApiRoutes.cpp's
        // internal-request begin/end lines) name WHO asked and whether this
        // was a retry. An older daemon ignores both headers.
        [[nodiscard]] httplib::Headers proxy_headers(const std::string& token, int attempt)
        {
            httplib::Headers headers{{"Authorization", "Bearer " + token}, {"X-Kaarne-Proxy-Attempt", std::to_string(attempt)}};
            // Own-client handshake: which build and which
            // /internal protocol number this kaarne.exe speaks. The daemon only
            // ADVISES on a mismatch (a 4xx gains a sentence); an older daemon
            // ignores both headers.
            headers.emplace(kaarne::kClientBuildHeaderNew, kaarne::client_build_label());
            headers.emplace(kaarne::kClientProtocolHeaderNew, std::to_string(kaarne::kInternalProtocol));
            if (const auto caller = kaarne::brand_env("AGENT_SESSION_ID"); caller && !caller->empty())
            {
                headers.emplace("X-Kaarne-Caller-Session", *caller);
            }
            return headers;
        }

        // Same connect/read/write timeouts KaarneIndexRemote.cpp's own client
        // uses — this is a loopback call to a process on the same machine
        // (the daemon's own bind address, KAARNE_DAEMON_URL), never a real
        // network hop, so these are generous ceilings against a wedged
        // daemon, not a tuned budget. keep-alive ON, see
        // ProxyConnectionPool below and kProxyKeepAliveReuseWindow's own
        // header comment.
        [[nodiscard]] std::unique_ptr<httplib::Client> make_client(const std::string& daemon_url)
        {
            auto client = std::make_unique<httplib::Client>(daemon_url);
            // httplib::Client(url) leaves its impl null for a URL
            // it cannot use (port 0 / out of range / non-numeric); every setter
            // and request on such a client dereferences that null (SIGSEGV,
            // httplib.h Client::set_connection_timeout). The URL is env/sidecar
            // controlled, so hand back the unusable client untouched and let
            // the caller (ClientLease::valid) refuse to use it.
            if (!client->is_valid())
            {
                return client;
            }
            client->set_connection_timeout(10, 0);
            client->set_read_timeout(60, 0);
            client->set_write_timeout(60, 0);
            client->set_keep_alive(true);
            return client;
        }

        // The per-process idle-connection pool (header
        // comment on kProxyKeepAliveReuseWindow has the full contract).
        // Idle entries per URL are appended on release, so each vector is
        // ordered by last_used ascending: if its BACK has aged past the
        // reuse window, every entry has.
        struct IdleClient
        {
            std::unique_ptr<httplib::Client> client;
            Clock::TimePoint last_used; // Clock::now() (steady_clock unless a test installed a source)
        };

        struct ProxyConnectionPool
        {
            std::mutex mutex;
            std::unordered_map<std::string, std::vector<IdleClient>> idle;
            std::atomic<long long> opened{0};
            std::atomic<long long> reused{0};
        };

        // Deliberately leaked (never destroyed): a static destructor
        // closing sockets after httplib's own static WSACleanup has run, at
        // process exit, buys nothing. The OS closes every socket anyway.
        [[nodiscard]] ProxyConnectionPool& connection_pool()
        {
            static auto* pool = new ProxyConnectionPool();
            return *pool;
        }

        std::atomic<int> injected_connect_failures{0};

        // One checked-out client. Lease is exclusive (httplib::Client
        // serializes concurrent requests on one connection, so two threads
        // must never share one). release_healthy() returns it to the pool;
        // a lease destroyed without that (the call failed) closes the
        // connection, so a broken socket is never reused.
        class ClientLease
        {
        public:
            explicit ClientLease(const std::string& daemon_url) : daemon_url_(daemon_url)
            {
                auto& pool = connection_pool();
                std::vector<IdleClient> expired;
                {
                    const std::lock_guard lock(pool.mutex);
                    auto& list = pool.idle[daemon_url_];
                    if (!list.empty())
                    {
                        if (Clock::now() - list.back().last_used < kProxyKeepAliveReuseWindow)
                        {
                            client_ = std::move(list.back().client);
                            list.pop_back();
                        }
                        else
                        {
                            expired = std::move(list); // all older than the back -- all expired
                            list.clear();
                        }
                    }
                }
                expired.clear(); // closes those sockets outside the lock
                if (client_)
                {
                    pool.reused.fetch_add(1, std::memory_order_relaxed);
                }
                else
                {
                    client_ = make_client(daemon_url_);
                    pool.opened.fetch_add(1, std::memory_order_relaxed);
                }
            }

            ClientLease(const ClientLease&) = delete;
            ClientLease& operator=(const ClientLease&) = delete;

            // False when the daemon URL could not be turned into a usable
            // client: the caller must not issue a request.
            [[nodiscard]] bool valid() const { return client_ && client_->is_valid(); }

            [[nodiscard]] httplib::Client& client() { return *client_; }

            void release_healthy()
            {
                auto& pool = connection_pool();
                std::vector<IdleClient> evicted;
                {
                    const std::lock_guard lock(pool.mutex);
                    auto& list = pool.idle[daemon_url_];
                    list.push_back(IdleClient{.client = std::move(client_), .last_used = Clock::now()});
                    while (list.size() > kProxyIdleConnectionsPerUrl)
                    {
                        evicted.push_back(std::move(list.front()));
                        list.erase(list.begin());
                    }
                }
            }

        private:
            std::string daemon_url_;
            std::unique_ptr<httplib::Client> client_;
        };

        [[nodiscard]] bool is_connect_failure(httplib::Error error)
        {
            return error == httplib::Error::Connection || error == httplib::Error::ConnectionTimeout;
        }

        // How many connect attempts THIS thread's most recent proxy call
        // made, read by make_transport_error below to say so in the error
        // text. Thread-local because a proxy_* call is one synchronous
        // sequence on one thread: call_with_stale_coord_retry writes it,
        // then the same function's make_transport_error reads it right after.
        thread_local int t_last_connect_attempts = 1;

        // true for the two failure
        // shapes that mean "the daemon_url/daemon_token this call was
        // given are no longer good," as opposed to an ordinary business-
        // logic error (404 unknown session, 400 bad request, ...) that
        // retrying with different coordinates could never fix: a 401 (this
        // exact token no longer authenticates — the daemon minted a new
        // one since this process cached it) or no response at all
        // (connection refused/reset — the daemon rebound its port since
        // this process cached its URL). Every other status is left alone.
        [[nodiscard]] bool looks_like_stale_daemon_coords(const httplib::Result& response)
        {
            return !response || response->status == 401;
        }

        // One bounded attempt to find a BETTER daemon_url/daemon_token
        // than what a just-failed call used, straight from THIS process's
        // own sidecar (KAARNE_PROJECT_ROOT first, then KAARNE_REPO_ROOT —
        // same order Server::refresh_nested_daemon_coords uses, and for
        // the same reason: a long-lived process's cwd is not a reliable
        // "where did provisioning put my sidecar" signal, while these two
        // env vars are fixed for the process's whole life). nullopt when
        // the sidecar has nothing usable, or has EXACTLY the pair the
        // caller already tried — retrying with identical coordinates
        // would just reproduce the same failure, and this must never loop.
        [[nodiscard]] std::optional<std::pair<std::string, std::string>> refreshed_daemon_coords_if_different(
            const std::string& daemon_url, const std::string& daemon_token)
        {
            kaarne::DaemonSidecarCoords fresh;
            if (const auto project_root = kaarne::brand_env("PROJECT_ROOT"); project_root && !project_root->empty())
            {
                fresh = kaarne::read_daemon_sidecar(*project_root);
            }
            if (!fresh.daemon_url && !fresh.daemon_token)
            {
                if (const auto repo_root = kaarne::brand_env("REPO_ROOT"); repo_root && !repo_root->empty())
                {
                    fresh = kaarne::read_daemon_sidecar(*repo_root);
                }
            }
            if (!fresh.daemon_url || !fresh.daemon_token)
            {
                return std::nullopt;
            }
            if (*fresh.daemon_url == daemon_url && *fresh.daemon_token == daemon_token)
            {
                return std::nullopt;
            }
            return std::make_pair(*fresh.daemon_url, *fresh.daemon_token);
        }

        // The ONE bounded retry every proxy_* function
        // below applies uniformly: call `make_call` once with the
        // coordinates the caller was given; if the response looks like a
        // stale-coordinate failure (looks_like_stale_daemon_coords above)
        // AND the sidecar currently disagrees with those coordinates,
        // retry `make_call` exactly once with the fresh pair. Never loops
        // — a second failure (with the fresh pair, or because the sidecar
        // had nothing new) is returned to the caller exactly as-is. The
        // common case (the daemon's coordinates were already right) never
        // even calls refreshed_daemon_coords_if_different, so it costs
        // nothing beyond the one HTTP call every proxy_* function already
        // makes — no extra sidecar file read on the hot
        // path.
        //
        // Each of those (at most two) coordinate pairs gets up to
        // kProxyConnectAttempts attempts, backing off kProxyConnectBackoff
        // between them, but ONLY while the failure is connect-level
        // (is_connect_failure: the request never reached the daemon, so
        // retrying cannot double a launch). Before each retry, the sidecar is
        // checked: if it has DIFFERENT coordinates (a daemon restart, not a
        // transient failure), the same-coordinate retries stop and the
        // stale-coordinate switch above takes over at once, instead of
        // burning the backoff on a port nothing will ever listen on again.
        template <typename MakeCall>
        [[nodiscard]] httplib::Result call_with_connect_retry(
            const std::string& daemon_url, const std::string& daemon_token, MakeCall& make_call, int& attempts_used)
        {
            httplib::Result response;
            for (int attempt = 1; attempt <= kProxyConnectAttempts; ++attempt)
            {
                if (attempt > 1)
                {
                    if (refreshed_daemon_coords_if_different(daemon_url, daemon_token))
                    {
                        break;
                    }
                    Clock::sleep(kProxyConnectBackoff[attempt - 2]); // sleep_for unless a test installed a clock source
                }
                ++attempts_used;
                int injected = injected_connect_failures.load();
                bool inject = false;
                while (injected > 0 && !(inject = injected_connect_failures.compare_exchange_weak(injected, injected - 1)))
                {
                }
                if (inject)
                {
                    response = httplib::Result(nullptr, httplib::Error::Connection);
                }
                else
                {
                    ClientLease lease(daemon_url);
                    if (!lease.valid())
                    {
                        // An unusable URL (zero/out-of-range/non-numeric
                        // port...) can never connect, so no request is issued. Error::Unknown
                        // (not Connection) so is_connect_failure stops the retry loop at once
                        // instead of backing off against a URL that cannot work; the stale-
                        // coordinate path above may still swap in a good sidecar URL.
                        response = httplib::Result(nullptr, httplib::Error::Unknown);
                    }
                    else
                    {
                        response = make_call(lease.client(), proxy_headers(daemon_token, attempt));
                        if (response)
                        {
                            lease.release_healthy(); // any HTTP response at all: the connection itself is fine
                        }
                    }
                }
                if (response || !is_connect_failure(response.error()))
                {
                    break;
                }
            }
            return response;
        }

        template <typename MakeCall>
        [[nodiscard]] httplib::Result call_with_stale_coord_retry(
            const std::string& daemon_url, const std::string& daemon_token, MakeCall&& make_call)
        {
            int attempts_used = 0;
            auto response = call_with_connect_retry(daemon_url, daemon_token, make_call, attempts_used);
            if (looks_like_stale_daemon_coords(response))
            {
                if (auto fresh = refreshed_daemon_coords_if_different(daemon_url, daemon_token))
                {
                    response = call_with_connect_retry(fresh->first, fresh->second, make_call, attempts_used);
                }
            }
            t_last_connect_attempts = attempts_used;
            return response;
        }

        // Every internal route responds either with the success shape a
        // caller expects, or `{"error": {"code": int, "message": string}}`
        // (Mcp::write_api_error's own shape, ApiRoutes.cpp) — this is the
        // one place that turns a non-2xx/network failure into a kaarne::Error
        // every function below returns.
        [[nodiscard]] Error make_transport_error(const httplib::Result& response, std::string_view what)
        {
            if (!response)
            {
                // The httplib error kind stays verbatim in
                // the parentheses (FIX DIRECTION (c): "keep it"); the
                // attempt count follows it whenever the connect retry ran.
                std::string message =
                    std::string(what) + ": lost connection to the daemon (" + httplib::to_string(response.error()) + ")";
                if (t_last_connect_attempts > 1)
                {
                    message += " after " + std::to_string(t_last_connect_attempts) + " connect attempts";
                }
                return Error{.code = 0, .message = std::move(message)};
            }
            auto body = nlohmann::json::parse(response->body, nullptr, false);
            if (!body.is_discarded() && body.contains("error") && body.at("error").is_object())
            {
                const auto& error = body.at("error");
                // "code" on the wire is a string on the /internal routes'
                // ordinary path (write_api_error's own convention elsewhere)
                // OR a real InterruptErrorKind int for /interrupt's failure
                // shape specifically (proxy_interrupt handles that one
                // itself, before reaching here) — this generic fallback
                // never needs to interpret it, only relay the message.
                return Error{.code = response->status, .message = std::string(what) + ": " + error.value("message", response->body)};
            }
            return Error{
                .code = response->status,
                .message = std::string(what) + ": daemon responded with HTTP " + std::to_string(response->status)};
        }
    } // namespace

    std::optional<nlohmann::json> proxy_fetch_daemon_identity(const std::string& daemon_url, int timeout_ms)
    {
        if (daemon_url.empty())
        {
            return std::nullopt;
        }
        try
        {
            httplib::Client client(daemon_url);
            // A URL httplib cannot use (port 0, out of range,
            // non-numeric...) leaves the client's impl null, and the setters
            // below would dereference it (SIGSEGV). KAARNE_DAEMON_URL / the
            // sidecar are environment-controlled, so: unknown daemon => null.
            if (!client.is_valid())
            {
                return std::nullopt;
            }
            const int seconds = timeout_ms / 1000;
            const int micros = (timeout_ms % 1000) * 1000;
            client.set_connection_timeout(seconds, micros);
            client.set_read_timeout(seconds, micros);
            client.set_write_timeout(seconds, micros);
            client.set_keep_alive(false);
            const auto response = client.Get("/api/version");
            if (!response || response->status != 200)
            {
                return std::nullopt;
            }
            const auto body = nlohmann::json::parse(response->body, nullptr, false);
            // "version" is the daemon's own key, the only one read.
            if (body.is_discarded() || !body.is_object() || !body.contains("version"))
            {
                return std::nullopt;
            }
            nlohmann::json identity = nlohmann::json::object();
            identity["version"] = body.at("version");
            for (const char* key : {"commit", "dirty", "buildTime", "pid", "schemaVersion", "startedAt"})
            {
                if (const auto it = body.find(key); it != body.end())
                {
                    identity[key] = *it;
                }
            }
            return identity;
        }
        catch (const std::exception&)
        {
            return std::nullopt;
        }
    }

    namespace
    {
        constexpr std::string_view kHostDirect = "direct";
        constexpr std::string_view kHostWindowsCmdShim = "windows_cmd_shim";

        // The contract's bare set for a windows_cmd_shim element (header).
        [[nodiscard]] bool cmd_shim_bare(std::string_view value)
        {
            if (value.empty())
            {
                return false;
            }
            for (const char c : value)
            {
                const bool bare = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                                  c == '.' || c == '/' || c == ':' || c == '@' || c == '+' || c == '\\';
                if (!bare)
                {
                    return false;
                }
            }
            return true;
        }

        // nullopt = the element can ride cmd.exe as data; else why not.
        [[nodiscard]] std::optional<std::string> cmd_shim_refusal(std::string_view value, std::size_t index)
        {
            for (const char c : value)
            {
                const auto byte = static_cast<unsigned char>(c);
                if (c == '"' || c == '%' || c == '!' || byte < 0x20 || byte == 0x7F)
                {
                    return "argv[" + std::to_string(index) + "] holds a character cmd.exe cannot pass as data (a quote, %, ! or a control "
                                                             "character); host \"windows_cmd_shim\" refuses it";
                }
            }
            if (!cmd_shim_bare(value) && !value.empty() && value.back() == '\\')
            {
                return "argv[" + std::to_string(index) + "] ends in a backslash, which would escape its closing quote under host "
                                                         "\"windows_cmd_shim\"";
            }
            return std::nullopt;
        }
    } // namespace

    std::expected<nlohmann::json, std::string> proxy_command_json(const Platform::CommandSpec& command)
    {
        std::vector<std::string> argv;
        std::string_view host = kHostDirect;
        switch (command.host)
        {
        case Platform::CommandHost::direct:
        case Platform::CommandHost::windows_cmd_shim:
            argv.push_back(command.program.value);
            for (const auto& arg : command.args)
            {
                argv.push_back(arg.value);
            }
            if (command.host == Platform::CommandHost::windows_cmd_shim)
            {
                host = kHostWindowsCmdShim;
            }
            break;
        case Platform::CommandHost::command_line:
            argv = Platform::command_line_argv(command);
            break;
        case Platform::CommandHost::script:
            return std::unexpected(std::string("a script-host command cannot be proxied as an argv"));
        }
        if (argv.empty() || argv.front().empty())
        {
            return std::unexpected(std::string("the command has no program"));
        }
        nlohmann::json out{{"argv", argv}};
        if (host != kHostDirect)
        {
            out["host"] = std::string(host);
        }
        return out;
    }

    std::expected<Platform::CommandSpec, std::string> command_spec_from_proxy_json(const nlohmann::json& body)
    {
        if (!body.is_object())
        {
            return std::unexpected(std::string("the request body is not a JSON object"));
        }
        if (body.contains("commandLine"))
        {
            return std::unexpected(std::string(
                "\"commandLine\" (a raw command string) is no longer accepted; send \"argv\": an array of strings, argv[0] the program"));
        }
        const auto argv_it = body.find("argv");
        if (argv_it == body.end() || !argv_it->is_array() || argv_it->empty())
        {
            return std::unexpected(std::string("\"argv\" must be a non-empty array of strings, argv[0] the program"));
        }
        Platform::CommandHost host = Platform::CommandHost::direct;
        if (const auto host_it = body.find("host"); host_it != body.end())
        {
            if (!host_it->is_string())
            {
                return std::unexpected(std::string("\"host\" must be \"direct\" or \"windows_cmd_shim\""));
            }
            const auto value = host_it->get<std::string>();
            if (value == kHostWindowsCmdShim)
            {
                host = Platform::CommandHost::windows_cmd_shim;
            }
            else if (value != kHostDirect)
            {
                return std::unexpected(std::string("\"host\" must be \"direct\" or \"windows_cmd_shim\""));
            }
        }
        Platform::CommandSpec spec;
        spec.host = host;
        spec.windows_quoting = Platform::WindowsQuoting::argv;
        for (std::size_t i = 0; i < argv_it->size(); ++i)
        {
            const auto& element = argv_it->at(i);
            if (!element.is_string())
            {
                return std::unexpected("argv[" + std::to_string(i) + "] is not a string");
            }
            auto value = element.get<std::string>();
            if (value.find('\0') != std::string::npos)
            {
                return std::unexpected("argv[" + std::to_string(i) + "] holds a NUL character");
            }
            if (i == 0 && value.empty())
            {
                return std::unexpected(std::string("argv[0] (the program) is empty"));
            }
            Platform::CommandArg arg(std::move(value));
            if (host == Platform::CommandHost::windows_cmd_shim)
            {
                if (auto refused = cmd_shim_refusal(arg.value, i))
                {
                    return std::unexpected(std::move(*refused));
                }
                if (!cmd_shim_bare(arg.value))
                {
                    arg.windows_quoting = Platform::WindowsQuoting::always_wrap; // a bare one: `argv` writes it as is
                }
            }
            if (i == 0)
            {
                spec.program = std::move(arg);
            }
            else
            {
                spec.args.push_back(std::move(arg));
            }
        }
        return spec;
    }

    std::expected<ProxyStartResult, Error> proxy_start(
        const std::string& daemon_url, const std::string& daemon_token, const Platform::CommandSpec& command,
        const std::filesystem::path& working_dir, const std::vector<std::pair<std::string, std::string>>& env_overrides,
        bool supports_control_request_interrupt, std::optional<CodexThreadOptions> codex_options)
    {
        auto command_json = proxy_command_json(command);
        if (!command_json)
        {
            return std::unexpected(Error{.code = 0, .message = "proxy_start: " + command_json.error()});
        }
        auto env_json = nlohmann::json::array();
        for (const auto& [name, value] : env_overrides)
        {
            env_json.push_back(nlohmann::json::array({name, value}));
        }
        nlohmann::json request_body = std::move(*command_json);
        request_body["workingDir"] = utf8_string(working_dir);
        request_body["envOverrides"] = std::move(env_json);
        request_body["supportsControlRequestInterrupt"] = supports_control_request_interrupt;
        if (codex_options)
        {
            // See the header. The daemon owns the process
            // working directory; never send a second cwd that could disagree.
            nlohmann::json codex{{"clientVersion", codex_options->client_version},
                {"sandbox", codex_options->sandbox},
                {"approvalPolicy", codex_options->approval_policy}};
            if (codex_options->resume_thread_id)
            {
                codex["resumeThreadId"] = *codex_options->resume_thread_id;
            }
            if (codex_options->model)
            {
                codex["model"] = *codex_options->model;
            }
            if (codex_options->base_instructions)
            {
                codex["baseInstructions"] = *codex_options->base_instructions;
            }
            if (codex_options->developer_instructions)
            {
                codex["developerInstructions"] = *codex_options->developer_instructions;
            }
            request_body["codex"] = std::move(codex);
        }

        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post("/internal/agent-processes", headers, request_body.dump(), "application/json");
        });
        if (!response || response->status != 201)
        {
            return std::unexpected(make_transport_error(response, "proxy_start"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        if (body.is_discarded() || !body.contains("sessionId") || !body.at("sessionId").is_string())
        {
            return std::unexpected(Error{.code = 0, .message = "proxy_start: daemon returned an unrecognized response"});
        }
        // "osPid" is present whenever the daemon's own
        // AgentSessionRegistry::pid_for answered right after start() (see
        // ApiRoutes.cpp's POST /internal/agent-processes handler), absent
        // on the rare miss; either way this is not itself a failure —
        // ProxyStartResult::os_pid's own comment (RegistryProxyClient.hpp).
        std::optional<long long> os_pid;
        if (body.contains("osPid") && body.at("osPid").is_number_integer())
        {
            os_pid = body.at("osPid").get<long long>();
        }
        return ProxyStartResult{.session_id = body.at("sessionId").get<std::string>(), .os_pid = os_pid};
    }

    std::expected<nlohmann::json, Error> proxy_codex_requests(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id)
    {
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Get("/internal/agent-processes/" + session_id + "/codex-requests", headers);
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_codex_requests"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        if (body.is_discarded() || !body.is_object() || !body.contains("requests") || !body.at("requests").is_array())
        {
            return std::unexpected(Error{.code = 0, .message = "proxy_codex_requests: daemon returned an unrecognized response"});
        }
        return body;
    }

    std::expected<nlohmann::json, Error> proxy_codex_decide(const std::string& daemon_url, const std::string& daemon_token,
        const std::string& session_id, const std::string& decision, const std::string& request_id, const std::string& by,
        bool worktree_only)
    {
        nlohmann::json request_body{{"decision", decision}, {"by", by}};
        if (worktree_only)
        {
            request_body["worktreeOnly"] = true;
        }
        if (!request_id.empty())
        {
            request_body["requestId"] = request_id;
        }
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post("/internal/agent-processes/" + session_id + "/codex-requests/decide", headers, request_body.dump(),
                "application/json");
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_codex_decide"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        if (body.is_discarded() || !body.is_object() || !body.contains("requestId"))
        {
            return std::unexpected(Error{.code = 0, .message = "proxy_codex_decide: daemon returned an unrecognized response"});
        }
        return body;
    }

    std::expected<RegistryProxyStatus, Error> proxy_status(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id)
    {
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Get("/internal/agent-processes/" + session_id, headers);
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_status"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        if (body.is_discarded())
        {
            return std::unexpected(Error{.code = 0, .message = "proxy_status: daemon returned an unrecognized response"});
        }
        return RegistryProxyStatus{
            .exists = body.value("exists", false),
            .running = body.value("running", false),
            .needs_input = body.value("needsInput", false),
        };
    }

    std::expected<void, Error> proxy_queue_message(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& text,
        const std::string& from, const std::string& question_id, const std::string& channel_id, std::int64_t post_id)
    {
        nlohmann::json request_body{{"text", text}};
        if (!from.empty())
        {
            request_body["from"] = from;
        }
        if (!question_id.empty())
        {
            request_body["questionId"] = question_id;
        }
        if (!channel_id.empty())
        {
            request_body["channelId"] = channel_id;
            request_body["postId"] = post_id;
        }
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post(
                "/internal/agent-processes/" + session_id + "/messages", headers, request_body.dump(), "application/json");
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_queue_message"));
        }
        return {};
    }

    std::expected<void, Error> proxy_enter_wait(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id,
        std::chrono::system_clock::time_point deadline)
    {
        const auto deadline_epoch_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline.time_since_epoch()).count();
        const nlohmann::json request_body{{"deadlineEpochMs", deadline_epoch_ms}};
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post(
                "/internal/agent-processes/" + session_id + "/wait", headers, request_body.dump(), "application/json");
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_enter_wait"));
        }
        return {};
    }

    namespace
    {
        [[nodiscard]] std::expected<std::vector<std::string>, Error> parse_wait_messages_response(
            const httplib::Result& response, std::string_view what)
        {
            if (!response || response->status != 200)
            {
                return std::unexpected(make_transport_error(response, what));
            }
            auto body = nlohmann::json::parse(response->body, nullptr, false);
            if (body.is_discarded() || !body.contains("messages") || !body.at("messages").is_array())
            {
                return std::unexpected(Error{.code = 0, .message = std::string(what) + ": daemon returned an unrecognized response"});
            }
            std::vector<std::string> messages;
            for (const auto& entry : body.at("messages"))
            {
                if (entry.is_string())
                {
                    messages.push_back(entry.get<std::string>());
                }
            }
            return messages;
        }
    } // namespace

    std::expected<std::vector<std::string>, Error> proxy_exit_wait(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id)
    {
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Delete("/internal/agent-processes/" + session_id + "/wait", headers);
        });
        return parse_wait_messages_response(response, "proxy_exit_wait");
    }

    std::expected<std::vector<std::string>, Error> proxy_take_wait_messages(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id)
    {
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Get("/internal/agent-processes/" + session_id + "/wait/messages", headers);
        });
        return parse_wait_messages_response(response, "proxy_take_wait_messages");
    }

    std::vector<AgentSessionRegistry::WaitMessage> parse_wait_message_details(const nlohmann::json& body)
    {
        std::vector<AgentSessionRegistry::WaitMessage> out;
        if (body.contains("details") && body.at("details").is_array())
        {
            for (const auto& entry : body.at("details"))
            {
                if (!entry.is_object() || !entry.contains("text") || !entry.at("text").is_string())
                {
                    continue; // same "skip what isn't recognizable" rule parse_wait_messages_response applies
                }
                AgentSessionRegistry::WaitMessage message{.text = entry.at("text").get<std::string>()};
                if (entry.contains("attachments") && entry.at("attachments").is_array())
                {
                    for (const auto& attachment : entry.at("attachments"))
                    {
                        if (!attachment.is_object())
                        {
                            continue;
                        }
                        message.attachments.push_back(AgentSessionRegistry::AttachmentSummary{
                            .name = attachment.value("name", std::string{}),
                            .bytes = attachment.value("bytes", static_cast<std::size_t>(0)),
                            .kind = attachment.value("kind", std::string{}),
                            .path = attachment.value("path", std::string{}),
                        });
                    }
                }
                message.from = entry.value("from", std::string{});
                message.thread_id = entry.value("threadId", std::string{});
                message.question_id = entry.value("questionId", std::string{});
                // A channel mention's ids. Without them the nested
                // waiter recorded its "inbound:" row with no channel, and reading
                // or posting in that channel never acknowledged it.
                message.channel_id = entry.value("channelId", std::string{});
                if (!message.channel_id.empty() && entry.contains("postId") && entry.at("postId").is_number_integer())
                {
                    message.post_id = entry.at("postId").get<std::int64_t>();
                }
                out.push_back(std::move(message));
            }
            return out;
        }
        // An older daemon (no `details`): one text-only entry per plain
        // string, exactly what the earlier caller built itself.
        if (body.contains("messages") && body.at("messages").is_array())
        {
            for (const auto& entry : body.at("messages"))
            {
                if (entry.is_string())
                {
                    out.push_back(AgentSessionRegistry::WaitMessage{.text = entry.get<std::string>()});
                }
            }
        }
        return out;
    }

    std::expected<std::vector<AgentSessionRegistry::WaitMessage>, Error> proxy_take_wait_messages_detailed(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id)
    {
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Get("/internal/agent-processes/" + session_id + "/wait/messages", headers);
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_take_wait_messages_detailed"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        if (body.is_discarded() || !body.is_object() || !body.contains("messages") || !body.at("messages").is_array())
        {
            return std::unexpected(
                Error{.code = 0, .message = "proxy_take_wait_messages_detailed: daemon returned an unrecognized response"});
        }
        return parse_wait_message_details(body);
    }

    std::expected<InterruptOutcome, Error> proxy_interrupt(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, InterruptFallback fallback)
    {
        // The harness-only mode is its own route (header
        // comment): never the historical /interrupt route with a flag.
        const std::string path = "/internal/agent-processes/" + session_id +
            (fallback == InterruptFallback::None ? "/interrupt/harness-only" : "/interrupt");
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post(path, headers, "", "application/json");
        });
        if (!response)
        {
            return std::unexpected(make_transport_error(response, "proxy_interrupt"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        if (response->status != 200)
        {
            // Preserve InterruptErrorKind's own numeric code (Agent
            // SessionRegistry.hpp) when the daemon sent one, so a future
            // caller that branches on interrupted.error().code (none does
            // today — see this action's own comment in ToolsOrchestrator.cpp)
            // keeps working unchanged whether the interrupt ran locally or
            // through this proxy.
            const int code = (!body.is_discarded() && body.contains("error") && body.at("error").is_object())
                ? body.at("error").value("code", 0)
                : 0;
            const std::string message = (!body.is_discarded() && body.contains("error") && body.at("error").is_object())
                ? body.at("error").value("message", response->body)
                : ("daemon responded with HTTP " + std::to_string(response->status));
            return std::unexpected(Error{.code = code, .message = "proxy_interrupt: " + message});
        }
        if (body.is_discarded() || !body.contains("mechanism") || !body.at("mechanism").is_string())
        {
            return std::unexpected(Error{.code = 0, .message = "proxy_interrupt: daemon returned an unrecognized response"});
        }
        const std::string mechanism = body.at("mechanism").get<std::string>();
        if (mechanism == "already_exited")
        {
            return InterruptOutcome{.mechanism = InterruptMechanism::AlreadyExited};
        }
        if (mechanism == "control_request")
        {
            return InterruptOutcome{.mechanism = InterruptMechanism::ControlRequest};
        }
        return InterruptOutcome{.mechanism = InterruptMechanism::ConsoleHelper};
    }

    std::expected<AgentSessionRegistry::QueueFirstOutcome, Error> proxy_queue_message_first(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& text,
        const std::string& from)
    {
        nlohmann::json request_body{{"text", text}};
        if (!from.empty())
        {
            request_body["from"] = from;
        }
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post(
                "/internal/agent-processes/" + session_id + "/messages/first", headers, request_body.dump(), "application/json");
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_queue_message_first"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        const std::string outcome =
            (!body.is_discarded() && body.contains("outcome") && body.at("outcome").is_string()) ? body.at("outcome").get<std::string>() : "";
        using Outcome = AgentSessionRegistry::QueueFirstOutcome;
        if (outcome == "wait_window")
        {
            return Outcome::WaitWindow;
        }
        if (outcome == "written_now")
        {
            return Outcome::WrittenNow;
        }
        if (outcome == "queued_front")
        {
            return Outcome::QueuedFront;
        }
        return std::unexpected(Error{.code = 0, .message = "proxy_queue_message_first: daemon returned an unrecognized response"});
    }

    std::expected<AgentSessionRegistry::InterruptRecord, Error> proxy_record_interrupt(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& by,
        const std::string& excerpt)
    {
        const nlohmann::json request_body{{"by", by}, {"excerpt", excerpt}};
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post(
                "/internal/agent-processes/" + session_id + "/last-interrupt", headers, request_body.dump(), "application/json");
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_record_interrupt"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        if (body.is_discarded() || !body.contains("atEpochMs") || !body.at("atEpochMs").is_number_integer())
        {
            return std::unexpected(Error{.code = 0, .message = "proxy_record_interrupt: daemon returned an unrecognized response"});
        }
        return AgentSessionRegistry::InterruptRecord{
            .by = body.value("by", by),
            .at = std::chrono::system_clock::time_point(std::chrono::milliseconds(body.at("atEpochMs").get<std::int64_t>())),
            .excerpt = body.value("message", excerpt),
        };
    }

    std::expected<void, Error> proxy_stop(const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id)
    {
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post("/internal/agent-processes/" + session_id + "/stop", headers, "", "application/json");
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_stop"));
        }
        return {};
    }

    std::expected<void, Error> proxy_erase(const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id)
    {
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Delete("/internal/agent-processes/" + session_id, headers);
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_erase"));
        }
        return {};
    }

    std::expected<ProxyReportResult, Error> proxy_report(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& outcome,
        const std::string& summary, const std::string& tests_run, const std::string& files_changed_json,
        const std::string& open_questions_json, const std::string& merged_tip, const std::string& gate_log,
        const std::string& filed_task_ids_json, const std::string& evidence_paths_json, const std::string& lane_merged_sha)
    {
        nlohmann::json request_body{
            {"sessionId", session_id},
            {"outcome", outcome},
            {"summary", summary},
            {"testsRun", tests_run},
            {"filesChangedJson", files_changed_json},
            {"openQuestionsJson", open_questions_json},
            {"mergedTip", merged_tip},
            {"gateLog", gate_log},
            {"filedTaskIdsJson", filed_task_ids_json},
            {"evidencePathsJson", evidence_paths_json},
        };
        if (!lane_merged_sha.empty())
        {
            request_body["laneMergedSha"] = lane_merged_sha; // raw, judged daemon-side
        }
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post("/internal/session-reports", headers, request_body.dump(), "application/json");
        });
        if (!response || response->status != 201)
        {
            return std::unexpected(make_transport_error(response, "proxy_report"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        if (body.is_discarded() || !body.contains("reportId") || !body.at("reportId").is_string())
        {
            return std::unexpected(Error{.code = 0, .message = "proxy_report: daemon returned an unrecognized response"});
        }
        ProxyReportResult result{.report_id = body.at("reportId").get<std::string>()};
        // Older daemons (pre-this-task) never
        // send `outcome` back -- fall back to the outcome this call itself
        // submitted rather than leaving it empty, so a rolling upgrade
        // (nested worktree on a fresh build, daemon still on an old one)
        // degrades to "no downgrade visibility" rather than an empty
        // outcome field in the tool result.
        result.outcome = body.value("outcome", outcome);
        if (body.contains("reasonDowngraded") && body.at("reasonDowngraded").is_string())
        {
            result.reason_downgraded = body.at("reasonDowngraded").get<std::string>();
        }
        if (body.contains("warnings") && body.at("warnings").is_array())
        {
            for (const auto& warning : body.at("warnings"))
            {
                if (warning.is_string())
                {
                    result.warnings.push_back(warning.get<std::string>());
                }
            }
        }
        return result;
    }

    std::expected<void, Error> proxy_claim(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& task_id, const std::string& session_id,
        std::optional<int> ttl_seconds)
    {
        nlohmann::json request_body{{"taskId", task_id}, {"sessionId", session_id}};
        request_body["ttlSeconds"] = ttl_seconds.has_value() ? nlohmann::json(*ttl_seconds) : nlohmann::json(nullptr);
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post("/internal/work-claims", headers, request_body.dump(), "application/json");
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_claim"));
        }
        return {};
    }

    std::expected<void, Error> proxy_release(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& task_id, const std::string& session_id)
    {
        const nlohmann::json request_body{{"taskId", task_id}, {"sessionId", session_id}};
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post("/internal/work-claims/release", headers, request_body.dump(), "application/json");
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_release"));
        }
        return {};
    }

    std::expected<ProxyWatchResult, Error> proxy_watch(
        const std::string& daemon_url, const std::string& daemon_token, std::int64_t workspace_id, const std::string& watcher_session_id,
        const std::string& target_session_id, const std::string& on_condition)
    {
        const nlohmann::json request_body{
            {"workspaceId", workspace_id},
            {"watcherSessionId", watcher_session_id},
            {"targetSessionId", target_session_id},
            {"on", on_condition},
        };
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post("/internal/watches", headers, request_body.dump(), "application/json");
        });
        if (!response || response->status != 201)
        {
            return std::unexpected(make_transport_error(response, "proxy_watch"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        if (body.is_discarded() || !body.contains("watchId") || !body.at("watchId").is_string())
        {
            return std::unexpected(Error{.code = 0, .message = "proxy_watch: daemon returned an unrecognized response"});
        }
        return ProxyWatchResult{.watch_id = body.at("watchId").get<std::string>()};
    }

    std::expected<ProxyHandoffRaiseQuestionResult, Error> proxy_handoff_raise_question(
        const std::string& daemon_url, const std::string& daemon_token, std::int64_t workspace_id, const std::string& title,
        const std::string& body_text, const std::string& raised_by_session_id)
    {
        const nlohmann::json request_body{
            {"workspaceId", workspace_id},
            {"title", title},
            {"body", body_text},
            {"raisedBySessionId", raised_by_session_id},
        };
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post("/internal/handoff-questions", headers, request_body.dump(), "application/json");
        });
        if (!response || response->status != 201)
        {
            return std::unexpected(make_transport_error(response, "proxy_handoff_raise_question"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        if (body.is_discarded() || !body.contains("questionId") || !body.at("questionId").is_string())
        {
            return std::unexpected(Error{.code = 0, .message = "proxy_handoff_raise_question: daemon returned an unrecognized response"});
        }
        return ProxyHandoffRaiseQuestionResult{
            .question_id = body.at("questionId").get<std::string>(), .raised_by_linked = body.value("raisedByLinked", false)};
    }

    std::expected<bool, Error> proxy_handoff_link_verifies(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& verifier_session_id,
        const std::string& target_session_id)
    {
        const nlohmann::json request_body{{"verifierSessionId", verifier_session_id}, {"targetSessionId", target_session_id}};
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post("/internal/handoff-verifies-links", headers, request_body.dump(), "application/json");
        });
        if (!response || response->status != 200)
        {
            return std::unexpected(make_transport_error(response, "proxy_handoff_link_verifies"));
        }
        auto body = nlohmann::json::parse(response->body, nullptr, false);
        return body.is_discarded() ? false : body.value("linked", false);
    }

    void inject_proxy_connect_failures_for_test(int count) { injected_connect_failures.store(count < 0 ? 0 : count); }

    ProxyConnectionStats proxy_connection_stats_for_test()
    {
        auto& pool = connection_pool();
        return ProxyConnectionStats{.connections_opened = pool.opened.load(), .connections_reused = pool.reused.load()};
    }

    void reset_proxy_connection_pool_for_test()
    {
        auto& pool = connection_pool();
        std::unordered_map<std::string, std::vector<IdleClient>> dropped;
        {
            const std::lock_guard lock(pool.mutex);
            dropped.swap(pool.idle);
            pool.opened.store(0);
            pool.reused.store(0);
        }
    }

    // See the header comment.
    std::string_view tool_wait_error_wire_code(AgentSessionRegistry::ToolWaitErrorKind kind)
    {
        switch (kind)
        {
        case AgentSessionRegistry::ToolWaitErrorKind::Unsupported:
            return "tool_wait_unsupported";
        case AgentSessionRegistry::ToolWaitErrorKind::UnknownSession:
            return "tool_wait_unknown_session";
        case AgentSessionRegistry::ToolWaitErrorKind::Failed:
            break;
        }
        return "tool_wait_failed";
    }

    namespace
    {
        [[nodiscard]] std::string tool_wait_path(const std::string& session_id, std::string_view operation = {})
        {
            std::string path = "/internal/agent-processes/" + session_id + "/tool-waits";
            if (!operation.empty())
            {
                path += "/" + std::string(operation);
            }
            return path;
        }

        // Success = the parsed JSON object body. Failure keeps the
        // ToolWaitErrorKind the route encoded; anything else (no response,
        // an older daemon without the route, an unparseable body) is Failed.
        [[nodiscard]] std::expected<nlohmann::json, Error> parse_tool_wait_response(const httplib::Result& response, std::string_view what)
        {
            using Kind = AgentSessionRegistry::ToolWaitErrorKind;
            if (!response || response->status != 200)
            {
                Error error = make_transport_error(response, what);
                Kind kind = Kind::Failed;
                if (response)
                {
                    auto body = nlohmann::json::parse(response->body, nullptr, false);
                    if (!body.is_discarded() && body.is_object() && body.contains("error") && body.at("error").is_object())
                    {
                        const std::string code = body.at("error").value("code", std::string{});
                        if (code == tool_wait_error_wire_code(Kind::Unsupported))
                        {
                            kind = Kind::Unsupported;
                        }
                        else if (code == tool_wait_error_wire_code(Kind::UnknownSession))
                        {
                            kind = Kind::UnknownSession;
                        }
                    }
                }
                error.code = static_cast<int>(kind);
                return std::unexpected(std::move(error));
            }
            auto body = nlohmann::json::parse(response->body, nullptr, false);
            if (body.is_discarded() || !body.is_object())
            {
                return std::unexpected(Error{.code = static_cast<int>(Kind::Failed),
                    .message = std::string(what) + ": daemon returned an unrecognized response"});
            }
            return body;
        }

        [[nodiscard]] Error unrecognized_tool_wait_response(std::string_view what)
        {
            return Error{.code = static_cast<int>(AgentSessionRegistry::ToolWaitErrorKind::Failed),
                .message = std::string(what) + ": daemon returned an unrecognized response"};
        }
    } // namespace

    std::expected<std::string, Error> proxy_open_tool_wait(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, std::chrono::milliseconds timeout)
    {
        const nlohmann::json request{{"timeoutMs", timeout.count()}};
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post(tool_wait_path(session_id), headers, request.dump(), "application/json");
        });
        auto body = parse_tool_wait_response(response, "proxy_open_tool_wait");
        if (!body)
        {
            return std::unexpected(body.error());
        }
        if (!body->contains("handle") || !body->at("handle").is_string())
        {
            return std::unexpected(unrecognized_tool_wait_response("proxy_open_tool_wait"));
        }
        return body->at("handle").get<std::string>();
    }

    std::expected<std::vector<AgentSessionRegistry::ToolWaitReserved>, Error> proxy_reserve_tool_wait(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& handle)
    {
        const nlohmann::json request{{"handle", handle}};
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post(tool_wait_path(session_id, "reserve"), headers, request.dump(), "application/json");
        });
        auto body = parse_tool_wait_response(response, "proxy_reserve_tool_wait");
        if (!body)
        {
            return std::unexpected(body.error());
        }
        // 64 = kMaxToolResultReceipts: the owner never reserves more.
        if (!body->contains("messages") || !body->at("messages").is_array() || body->at("messages").size() > 64)
        {
            return std::unexpected(unrecognized_tool_wait_response("proxy_reserve_tool_wait"));
        }
        std::vector<AgentSessionRegistry::ToolWaitReserved> messages;
        for (const auto& entry : body->at("messages"))
        {
            if (!entry.is_object() || !entry.contains("id") || !entry.at("id").is_string() || !entry.contains("text")
                || !entry.at("text").is_string())
            {
                return std::unexpected(unrecognized_tool_wait_response("proxy_reserve_tool_wait"));
            }
            AgentSessionRegistry::ToolWaitReserved message{
                .id = entry.at("id").get<std::string>(), .text = entry.at("text").get<std::string>(), .from = {}, .thread_id = {}};
            if (entry.contains("from") && entry.at("from").is_string())
            {
                message.from = entry.at("from").get<std::string>();
            }
            if (entry.contains("threadId") && entry.at("threadId").is_string())
            {
                message.thread_id = entry.at("threadId").get<std::string>();
            }
            messages.push_back(std::move(message));
        }
        return messages;
    }

    std::expected<std::string, Error> proxy_prepare_tool_result(const std::string& daemon_url, const std::string& daemon_token,
        const std::string& session_id, const std::string& handle, const std::string& result)
    {
        const nlohmann::json request{{"handle", handle}, {"result", result}};
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post(tool_wait_path(session_id, "prepare"), headers, request.dump(), "application/json");
        });
        auto body = parse_tool_wait_response(response, "proxy_prepare_tool_result");
        if (!body)
        {
            return std::unexpected(body.error());
        }
        if (!body->contains("result") || !body->at("result").is_string())
        {
            return std::unexpected(unrecognized_tool_wait_response("proxy_prepare_tool_result"));
        }
        return body->at("result").get<std::string>();
    }

    std::expected<void, Error> proxy_close_tool_wait(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& handle)
    {
        const nlohmann::json request{{"handle", handle}};
        auto response = call_with_stale_coord_retry(daemon_url, daemon_token, [&](httplib::Client& client, const httplib::Headers& headers) {
            return client.Post(tool_wait_path(session_id, "close"), headers, request.dump(), "application/json");
        });
        auto body = parse_tool_wait_response(response, "proxy_close_tool_wait");
        if (!body)
        {
            return std::unexpected(body.error());
        }
        return {};
    }
} // namespace kaarne::Orchestrator
