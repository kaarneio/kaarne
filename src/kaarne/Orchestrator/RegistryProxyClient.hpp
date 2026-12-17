// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Single-owner spawning: the HTTP daemon is the single
// process that spawns and holds every agent process; a nested stdio
// kaarne.exe forwards orchestrator launch/send/interrupt/stop over HTTP.
//
// AgentSessionRegistry (this same directory) is an in-memory, per-OS-process
// map — a NESTED per-session kaarne.exe (one per spawned agent session,
// KAARNE_AGENT_SESSION_ID set) has its own, empty instance of it, invisible
// to the HTTP daemon. This header is the other half of that seam: every
// function here mirrors one AgentSessionRegistry method a nested process can
// no longer call locally, and instead makes ONE blocking HTTP call to the
// daemon's own internal registry routes (Mcp::Server::register_api_routes'
// own "/internal/agent-processes..." family, ApiRoutes.cpp), so the actual
// OS process always ends up owned by the daemon regardless of which
// process's `orchestrator` tool call asked for it — closing the "the
// launching lead's own nested kaarne.exe exiting kills its still-running
// children" bug this whole header exists to fix.
//
// Deliberately NOT authenticated with a principal bearer token (Storage::
// PrincipalStore) or a new per-session credential — the rule of full
// stdio/operator parity (not a new scoped-token mechanism) already
// decided against inventing per-session permission tokens, and this channel doesn't need one: the depth/
// concurrency authorization ToolsOrchestrator.cpp's launch action performs
// already ran, correctly, in whichever process (nested or daemon) first
// received the tool call — it reads the shared database, unaffected by
// which process happens to run it. This channel exists purely so the
// ACTUAL AgentProcess ends up tracked by the daemon's own registry; the
// bearer credential here (KAARNE_DAEMON_TOKEN, a single secret generated
// once per daemon process lifetime and handed down to every spawned child's
// own environment, transitively, the same way KAARNE_AGENT_SESSION_ID
// already is — AgentSessionRegistry.cpp's own start()/restart()) only gates
// "is this caller one of my own spawned descendants," not "which session."

#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/AgentSessionRegistry.hpp" // InterruptErrorKind
#include "kaarne/Orchestrator/CodexHarness.hpp" // CodexThreadOptions (proxy_start's codex passthrough)
#include "kaarne/Orchestrator/ProcessSupervisor.hpp" // InterruptOutcome
#include "kaarne/Platform/Process.hpp" // CommandSpec, the proxy_start argv

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator
{
    // Connection reuse. Every proxy_*
    // call below used to open a brand-new loopback TCP connection
    // (keep-alive off), and a nested session's own wait/build-wait poll
    // loops make one or two such calls every 200 ms-2 s, so every poll tick
    // left a TIME_WAIT socket behind. The client now keeps a small per-
    // process pool of keep-alive connections per daemon URL:
    //   - an idle connection is reused only within kProxyKeepAliveReuseWindow
    //     of its last use, strictly UNDER the daemon's own server-side
    //     keep-alive timeout (kDaemonKeepAliveTimeoutSeconds, set explicitly
    //     by HttpServer.cpp). So the daemon can never close an idle
    //     connection while the client still considers it reusable; a
    //     static_assert in HttpServer.cpp ties the two together.
    //   - at most kProxyIdleConnectionsPerUrl idle connections are kept per
    //     URL; a connection whose call failed is discarded, never reused.
    // Cost, deliberately accepted: while an idle keep-alive connection is
    // open, the daemon holds one pool worker for it (httplib serves one
    // connection per worker), for at most kDaemonKeepAliveTimeoutSeconds
    // after the client's last call. The daemon's self-check now counts
    // worker occupancy per connection (Storage::http_workers_busy), so this
    // shows up there.
    inline constexpr int kDaemonKeepAliveTimeoutSeconds = 5;
    inline constexpr std::chrono::milliseconds kProxyKeepAliveReuseWindow{3000};
    inline constexpr std::size_t kProxyIdleConnectionsPerUrl = 2;

    // Bounded retry for a CONNECT-level
    // failure only (httplib::Error::Connection / ConnectionTimeout: no byte
    // of the request ever reached the daemon, so a retry is safe even for a
    // non-idempotent POST like proxy_start). kProxyConnectAttempts total
    // attempts, sleeping kProxyConnectBackoff[i] before retry i+1. A Read/
    // Write failure (the request may already have been handled, e.g. a
    // launch that spawned) is never retried here.
    inline constexpr int kProxyConnectAttempts = 3;
    inline constexpr std::chrono::milliseconds kProxyConnectBackoff[kProxyConnectAttempts - 1]{
        std::chrono::milliseconds(250), std::chrono::milliseconds(1000)};

    // Test-only fault injection: the next `count` proxy_* HTTP attempts made
    // by THIS process fail with httplib::Error::Connection before any socket
    // is opened. Deterministic stand-in for a transient loopback connect()
    // failure of a proxied launch, which cannot be produced on
    // demand against a real listener. 0 = off (the default). Never called
    // outside a doctest binary.
    void inject_proxy_connect_failures_for_test(int count);

    // Test-only: how many TCP connections this process's proxy client has
    // opened (new keep-alive clients created) since the last reset, and how
    // many calls reused a pooled one. Also drops every pooled idle
    // connection, so each test starts cold.
    struct ProxyConnectionStats
    {
        long long connections_opened = 0;
        long long connections_reused = 0;
    };
    [[nodiscard]] ProxyConnectionStats proxy_connection_stats_for_test();
    void reset_proxy_connection_pool_for_test();

    // One bounded GET
    // <daemon_url>/api/version (public: no token, no DB on the daemon side)
    // and the identity subset of its answer {version, commit, dirty,
    // buildTime, pid, schemaVersion, startedAt}. An older daemon whose body has
    // fewer fields yields the fields it has. nullopt on ANY failure (empty or
    // bad url, refused, timeout, non-200, non-JSON) -- ping reports
    // `"daemon": null`, never an error. Fresh non-keep-alive connection (no
    // pool interaction) so a diagnostic ping can never disturb the proxy pool.
    [[nodiscard]] std::optional<nlohmann::json> proxy_fetch_daemon_identity(const std::string& daemon_url, int timeout_ms);

    // Mirrors the three pieces of state AgentSessionRegistry::find() +
    // ::status() + ::needs_input() together expose, in one round trip
    // instead of three — the wait/send/broadcast call sites this backs all
    // need at most this shape. `running` implies `exists`; a session this
    // registry has never heard of (or has already erase()d) reports both
    // false. Never an Error on its own for "unknown session" — same
    // "absence is not a failure" convention find() itself already uses;
    // only a genuine transport/auth failure reaching the daemon is an Error.
    struct RegistryProxyStatus
    {
        bool exists = false;
        bool running = false;
        bool needs_input = false;
    };

    // proxy_start's own response now carries the
    // daemon's own os_pid alongside the sessionId it always returned, so
    // the nested caller can persist it itself, AFTER its own
    // create_agent_session call (ToolsOrchestrator.cpp's launch action).
    // Without this, a FIRST-EVER proxied launch's os_pid stayed permanently
    // null: the daemon-side best-effort Storage::set_os_pid write inside
    // its own POST /internal/agent-processes handler (ApiRoutes.cpp) races
    // strictly AHEAD of the nested caller's row insert (set_os_pid is an
    // UPDATE, not an upsert), so it silently no-ops on every first launch —
    // only a respawn/resume (the row already existing) ever saw it land.
    // `os_pid` is nullopt on the rare miss (the daemon's own
    // AgentSessionRegistry::pid_for came back empty right after start() —
    // effectively never in practice, but not assumed impossible), same
    // "absence is not a failure" convention as RegistryProxyStatus above.
    struct ProxyStartResult
    {
        std::string session_id;
        std::optional<long long> os_pid;
    };

    // Mirrors AgentSessionRegistry::start() — see that method's own header
    // comment for the parameter contract this passes through unchanged.
    // `daemon_url`/`daemon_token` are ToolDeps::daemon_url/daemon_token
    // (Mcp/ToolDeps.hpp) verbatim; every caller already checked both are
    // set before calling any function in this header.
    //
    // Codex options:
    // `codex_options` (a codex launch) travel as a `codex` object; the
    // daemon builds the session's Codex adapter from them, deriving the
    // thread cwd from `workingDir` (options.cwd is never sent). Omitted =
    // the request body is byte-identical to before.
    //
    // The command travels as an ARGV
    // (proxy_command_json below), never as a command-line string; the
    // daemon decodes it with command_spec_from_proxy_json and spawns the
    // spec itself (AgentSessionRegistry::start(CommandSpec)). `command`'s
    // own cwd/env fields are ignored: `working_dir`/`env_overrides` are
    // the wire's. A spec that cannot travel as an argv is refused before
    // any request is made.
    [[nodiscard]] std::expected<ProxyStartResult, Error> proxy_start(
        const std::string& daemon_url, const std::string& daemon_token, const Platform::CommandSpec& command,
        const std::filesystem::path& working_dir, const std::vector<std::pair<std::string, std::string>>& env_overrides,
        bool supports_control_request_interrupt, std::optional<CodexThreadOptions> codex_options = std::nullopt);

    // The POST /internal/agent-processes
    // command contract, both halves in one place (client: proxy_start;
    // server: ApiRoutes.cpp's handler).
    //
    //   "argv": [string, ...]   required; non-empty; argv[0] non-empty; no
    //                           element holds a NUL. Element i is exactly the
    //                           child's argument i (argv[0] = the program):
    //                           spaces, quotes, backslashes and shell
    //                           metacharacters are data, never interpreted
    //                           by a shell or re-split by the daemon.
    //   "host": "direct"        (default) the program itself, no shell, on
    //                           every OS.
    //         | "windows_cmd_shim"  a program Windows can only start through
    //                           cmd.exe (an npm .cmd shim such as codex.cmd):
    //                           Windows `cmd.exe /d /s /c "<line>"`, POSIX the
    //                           program directly. cmd.exe cannot carry every
    //                           byte as data, so on EVERY OS (one contract) an
    //                           element holding `"`, `%`, `!` or a control
    //                           character is refused; an element made only of
    //                           [A-Za-z0-9-_./:@+\] is written bare, any other
    //                           is wrapped in quotes (inside which cmd.exe's
    //                           & | < > ^ ( ) are literal) and refused when it
    //                           ends in a backslash (it would escape the
    //                           closing quote).
    //   "commandLine"           REMOVED: a request carrying it is refused
    //                           (the raw string form is retired).
    //
    // proxy_command_json: `command` as those fields (host direct or
    // windows_cmd_shim: program + args as they are; host command_line: one
    // configured line, sent as Platform::command_line_argv -- Windows the
    // MS-rule split, POSIX `/bin/sh -c <line>` -- with host direct; host
    // script: refused, never proxied). Error = why it cannot travel.
    [[nodiscard]] std::expected<nlohmann::json, std::string> proxy_command_json(const Platform::CommandSpec& command);

    // command_spec_from_proxy_json: the request body's argv/host as a
    // CommandSpec (Windows quoting per the contract above; cwd/env left
    // empty for the caller to fill). Error = the 400 message.
    [[nodiscard]] std::expected<Platform::CommandSpec, std::string> command_spec_from_proxy_json(const nlohmann::json& body);

    // Mirrors AgentSessionRegistry::find()+status()+needs_input() combined
    // — see RegistryProxyStatus's own comment above.
    [[nodiscard]] std::expected<RegistryProxyStatus, Error> proxy_status(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id);

    // Mirrors AgentSessionRegistry::queue_message() — text only (no image
    // attachments), matching every current orchestrator-tool call site this
    // backs (launch's initial prompt, send, broadcast — none of them accept
    // images; only the dashboard's own POST .../messages route does).
    //
    // `from` (optional; "" = omitted from the wire) is
    // the sender MessageOrigin::from the daemon route passes to
    // queue_message(), so a nested lead's send reaches a waiting target's
    // wait result with `from` set. An older daemon ignores the field.
    // `question_id` likewise ("" =
    // omitted): MessageOrigin::question_id for a ruling delivered by
    // Tools::rule_question from a nested answerer.
    // `channel_id`/`post_id`
    // likewise ("" / 0 = omitted): MessageOrigin::channel_id/post_id for a
    // channel @mention woken from a nested poster, so the target's wait
    // result and "inbound:" row carry the channel its read/post acknowledges.
    [[nodiscard]] std::expected<void, Error> proxy_queue_message(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& text,
        const std::string& from = {}, const std::string& question_id = {}, const std::string& channel_id = {}, std::int64_t post_id = 0);

    // Mirrors AgentSessionRegistry::enter_wait()/
    // exit_wait()/take_wait_messages() (see those methods' own header
    // comments, AgentSessionRegistry.hpp, for the full interrupt-and-send
    // design): a nested per-session kaarne.exe's own `orchestrator(wait)`
    // poll loop (ToolsOrchestrator.cpp) calls these three, in the same
    // should_proxy_to_daemon dispatch every OTHER registry_* helper in
    // that file already follows, so the DAEMON's own registry — the one
    // that actually owns this session's live AgentProcess under the
    // single-owner-spawning rule, and therefore the one
    // queue_message() a `send` aimed at this session will actually reach
    // — is the one that ends up tracking "is this session inside a wait
    // call right now."
    [[nodiscard]] std::expected<void, Error> proxy_enter_wait(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id,
        std::chrono::system_clock::time_point deadline);

    // Mirrors AgentSessionRegistry::exit_wait() — the returned vector is
    // whatever leftover, never-picked-up messages the daemon's own
    // exit_wait() handed back (WaitRegistrationGuard's own destructor,
    // ToolsOrchestrator.cpp, re-delivers these through the ordinary
    // registry_queue_message() path rather than losing them).
    [[nodiscard]] std::expected<std::vector<std::string>, Error> proxy_exit_wait(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id);

    // Mirrors AgentSessionRegistry::take_wait_messages().
    [[nodiscard]] std::expected<std::vector<std::string>, Error> proxy_take_wait_messages(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id);

    // Mirrors AgentSessionRegistry::
    // take_wait_messages_detailed(): same GET route and same single pop as
    // proxy_take_wait_messages() above, but reads the route's additive
    // `details` array ({text, attachments[{name,bytes,kind}], from?,
    // threadId?} per entry) so a NESTED session's own orchestrator(wait) --
    // i.e. every real agent's wait -- sees the same structured from/
    // threadId/attachments a local-registry wait does. Version skew both
    // ways: an older daemon that sends no `details` degrades to one
    // text-only WaitMessage per plain `messages` string (exactly what the
    // earlier caller built); an older nested client simply keeps calling
    // proxy_take_wait_messages() and never looks at `details`.
    [[nodiscard]] std::expected<std::vector<AgentSessionRegistry::WaitMessage>, Error> proxy_take_wait_messages_detailed(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id);

    // The pure parsing half of proxy_take_wait_messages_detailed(), exposed
    // so a test can pin the wire contract (details present / absent /
    // malformed entries skipped) without standing up a daemon.
    [[nodiscard]] std::vector<AgentSessionRegistry::WaitMessage> parse_wait_message_details(const nlohmann::json& body);

    // Mirrors
    // AgentSessionRegistry::open/reserve_tool_wait,
    // prepare_tool_result and close_tool_wait against the daemon that owns
    // the session's process generation (POST /internal/agent-processes/:id/
    // tool-waits[/reserve|/prepare|/close], ApiRoutes.cpp). The returned
    // Error's `code` keeps AgentSessionRegistry::ToolWaitErrorKind (the
    // route sends it as a string, mapped back here); a transport failure is
    // Failed. A failed prepare may have begun durable attempts: the caller
    // publishes nothing and never retries it. The stale-coordinate/connect
    // retry only ever re-sends a request no daemon executed.
    [[nodiscard]] std::expected<std::string, Error> proxy_open_tool_wait(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, std::chrono::milliseconds timeout);
    [[nodiscard]] std::expected<std::vector<AgentSessionRegistry::ToolWaitReserved>, Error> proxy_reserve_tool_wait(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& handle);
    [[nodiscard]] std::expected<std::string, Error> proxy_prepare_tool_result(const std::string& daemon_url, const std::string& daemon_token,
        const std::string& session_id, const std::string& handle, const std::string& result);
    [[nodiscard]] std::expected<void, Error> proxy_close_tool_wait(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& handle);

    // The wire spelling of ToolWaitErrorKind, shared by the route and the
    // client so the two cannot drift.
    [[nodiscard]] std::string_view tool_wait_error_wire_code(AgentSessionRegistry::ToolWaitErrorKind kind);

    // Mirrors AgentSessionRegistry::interrupt() — the returned Error's
    // `code`, on failure, is still one of InterruptErrorKind's values (this
    // header depends on AgentSessionRegistry.hpp only for that enum's
    // definition — ProcessSupervisor.hpp already pulls InterruptOutcome in,
    // see the include above).
    //
    // `fallback` mirrors
    // AgentSessionRegistry::interrupt()'s own parameter. ConsoleHelper (the
    // default — every pre-existing caller, byte-identical) posts to the
    // historical POST .../:id/interrupt route. None — a lead's interrupting
    // send, harness control_request ONLY — posts to a DISTINCT route,
    // POST .../:id/interrupt/harness-only, never to the old one with a flag:
    // a version-skewed daemon that predates this mode then answers 404
    // (nothing done) instead of silently ignoring a body flag and reaching
    // for the console Ctrl+C helper after its 3 s no-ack bound.
    [[nodiscard]] std::expected<InterruptOutcome, Error> proxy_interrupt(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id,
        InterruptFallback fallback = InterruptFallback::ConsoleHelper);

    // Mirrors AgentSessionRegistry
    // ::queue_message_first() (see that method's own header comment for the
    // three cases and why the caller's next step depends on which one
    // delivered the message): a nested lead's interrupting send reaches the
    // DAEMON's registry — the one that owns the target's live process — so
    // the message goes to the FRONT of that session's queue (or its open
    // wait window), exactly as the local path does, instead of the back.
    // POST .../:id/messages/first, a distinct route for the same version-
    // skew reason as proxy_interrupt's None mode above.
    [[nodiscard]] std::expected<AgentSessionRegistry::QueueFirstOutcome, Error> proxy_queue_message_first(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& text,
        const std::string& from = {});

    // Mirrors AgentSessionRegistry
    // ::record_interrupt() on the DAEMON's registry (the board's HTTP session
    // JSON reads it from there — ApiRoutes.cpp's GET /api/agent-sessions),
    // stamped with the daemon's own clock; returns the record the daemon
    // actually stored so the nested caller can surface/record the same one.
    [[nodiscard]] std::expected<AgentSessionRegistry::InterruptRecord, Error> proxy_record_interrupt(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& by,
        const std::string& excerpt);

    // Mirrors AgentSessionRegistry::stop().
    [[nodiscard]] std::expected<void, Error> proxy_stop(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id);

    // find() + kill() + wait(2000ms) + erase(), matching the orchestrator
    // `delete` action's own local sequence exactly (ToolsOrchestrator.cpp) —
    // also reused by `launch`'s cleanup-on-DB-failure path (which locally
    // only does kill()+erase(), no wait — the extra couple of seconds this
    // combined call spends waiting in that rare failure path is harmless).
    // Always succeeds from the caller's point of view unless the daemon
    // itself is unreachable (an unknown session id is not an error here,
    // same "nothing to do" convention erase() itself already has) — no
    // caller of this function currently inspects the returned Error's
    // message beyond logging it best-effort.
    [[nodiscard]] std::expected<void, Error> proxy_erase(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id);

    // The daemon owns a Codex
    // session's live adapter, so a nested lead reads and answers its pending
    // approval requests through GET / POST /internal/agent-processes/:id/
    // codex-requests[/decide] (ApiRoutes.cpp, beside the dashboard's
    // codex-requests routes). proxy_codex_requests returns the route's body
    // {sessionId, live, generation, requests: [{requestId, kind, method,
    // text, decisions}]} (CodexApprovalRequests.hpp codex_pending_briefs_json).
    // proxy_codex_decide sends {decision: "allow_once"|"deny", requestId?,
    // by, worktreeOnly?} (worktreeOnly limits allow_once to a file
    // change inside the child's own recorded worktree) and returns {sessionId, requestId, kind, decision, text,
    // stillPending}; a refusal is an Error whose `code` is the HTTP status
    // (400 = a decision the request cannot take, 409 = stale / nothing
    // pending / no live adapter), 0 for a transport failure.
    [[nodiscard]] std::expected<nlohmann::json, Error> proxy_codex_requests(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id);
    [[nodiscard]] std::expected<nlohmann::json, Error> proxy_codex_decide(const std::string& daemon_url, const std::string& daemon_token,
        const std::string& session_id, const std::string& decision, const std::string& request_id, const std::string& by,
        bool worktree_only = false);

    // Extends this file's established
    // "proxy the local-write action over HTTP when nested" pattern to five
    // orchestrator actions that previously wrote straight to deps.db in the
    // calling (possibly nested) process: report/claim/release/watch, and
    // handoff's own two DB-writing moments. Every `session_id`/`task_id`/
    // etc. argument below is ALREADY the value the calling process itself
    // resolved (an explicit tool argument, or deps.own_agent_session_id) --
    // proxying only moves WHICH process's WriteQueue performs the write,
    // never who it's attributed to. This channel carries no principal at
    // all (same as every function above), so a proxied write's author_id is
    // always nullopt daemon-side -- matching the nested/stdio caller's own
    // local author_id, which is nullopt for the identical reason:
    // CallContext::principal is only ever populated for a verified HTTP
    // bearer token, never the stdio transport every nested worktree child
    // actually uses (CallContext.hpp's own comment on this).

    struct ProxyReportResult
    {
        std::string report_id;
        // The FINAL outcome the daemon
        // actually stored, which may differ from the `outcome` this call
        // submitted: a Verifier's outcome="done" report gets downgraded to
        // "progress" server-side (kaarne::Mcp::apply_report_gate) when
        // `mergedTip`/`gateLog` don't check out. The nested/proxied caller
        // needs this back to build an honest tool-result text — see
        // handle_orchestrator_report_action's own comment on why the
        // check can only ever run on the daemon side for a proxied call
        // (the nested caller's own local db has no session_id row to
        // resolve a role from at all).
        std::string outcome;
        // nullopt = not downgraded. Set = apply_report_gate's own reason
        // string, surfaced verbatim back to the reporting session.
        std::optional<std::string> reason_downgraded;
        // The daemon's own warning lines for a done report (written, undeclared
        // deliverable candidates); empty = none, and for an older daemon that sends none.
        std::vector<std::string> warnings;
    };

    // Mirrors Storage::create_session_report + Storage::set_session_reported
    // — ToolsOrchestrator.cpp's own report action runs both in the same
    // write_queue job today; POST /internal/session-reports' own handler
    // (ApiRoutes.cpp) does the same on the daemon side. Empty
    // files_changed_json/open_questions_json/merged_tip/gate_log mean "not
    // recorded", same convention SessionReportDraft's own fields already
    // use. merged_tip/gate_log are the raw
    // caller-submitted values BEFORE verification — the daemon applies
    // apply_report_gate itself (it owns the real db, the real session role,
    // and the real KAARNE_PROJECT_ROOT; the nested caller has none of the
    // three) and returns the verified/downgraded result via
    // ProxyReportResult above.
    // filed_task_ids_json/
    // evidence_paths_json travel RAW (unvalidated) the same way merged_tip/
    // gate_log already do (this function's own header comment above): the
    // nested caller's own local db has no work rows to resolve `filed`
    // against and no authority to trust its own filesystem view for
    // `evidence` either — POST /internal/session-reports (ApiRoutes.cpp)
    // is the ONLY place either gets checked for a proxied call, exactly
    // like apply_report_gate already is. A refusal comes back as a non-201
    // response, already handled by make_transport_error's own generic
    // "relay {"error":{"message":...}} verbatim" path — no new result
    // field needed on ProxyReportResult for this.
    [[nodiscard]] std::expected<ProxyReportResult, Error> proxy_report(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& session_id, const std::string& outcome,
        const std::string& summary, const std::string& tests_run, const std::string& files_changed_json,
        const std::string& open_questions_json, const std::string& merged_tip = {}, const std::string& gate_log = {},
        const std::string& filed_task_ids_json = {}, const std::string& evidence_paths_json = {},
        const std::string& lane_merged_sha = {}); // Raw, only sent when non-empty

    // Mirrors Storage::claim_task. `ttl_seconds` nullopt means no expiry —
    // see claim_task's own header comment (WorkClaimStore.hpp).
    [[nodiscard]] std::expected<void, Error> proxy_claim(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& task_id, const std::string& session_id,
        std::optional<int> ttl_seconds);

    // Mirrors Storage::release_task_claim — a `false` result (no active
    // claim held by THIS session) is relayed as an Error here, same as the
    // local release action's own invalid_params wrapping around it
    // (ToolsOrchestrator.cpp) — no caller of this proxy wants the bare bool
    // back.
    [[nodiscard]] std::expected<void, Error> proxy_release(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& task_id, const std::string& session_id);

    struct ProxyWatchResult
    {
        std::string watch_id;
    };

    // Mirrors Storage::create_watch only. Deliberately does NOT also run
    // evaluate_watches_for_watcher's own immediate-fire check: that's a
    // read (list_active_watches_for_watcher) plus, on a match, a SEPARATE
    // write (mark_watch_fired) shared by every OTHER watch-evaluation call
    // site in this codebase (digest, session touch, drain-and-reap), not
    // something specific to the watch action alone — out of scope here (see the watch action's own call site, ToolsOrchestrator.cpp,
    // for the full reasoning). The caller still runs that check itself,
    // reading the shared db directly exactly as before.
    [[nodiscard]] std::expected<ProxyWatchResult, Error> proxy_watch(
        const std::string& daemon_url, const std::string& daemon_token, std::int64_t workspace_id, const std::string& watcher_session_id,
        const std::string& target_session_id, const std::string& on_condition);

    // `handoff` composes several steps (resolve/read a FROM session, gather
    // its summary+changes, then either raise a question OR launch a new
    // session) — only its own two DIRECT database writes are proxied here,
    // as two separate calls matching their two different moments in that
    // control flow (never one atomic step, unlike report/claim/release/
    // watch above): raising a question for a human handoff (create_
    // questions + the raised_by link — the local action already treats
    // both as one adjacent unit) happens BEFORE any session exists;
    // linking a NEW verifier session to the FROM session ("verifies") can
    // only happen AFTER handle_orchestrator_launch_action has already
    // returned a real session id — launch's own writes are not
    // proxied here (see ToolsOrchestrator.cpp's own launch
    // handler), only the extra "verifies" link handoff adds on top of it
    // is proxied here.
    struct ProxyHandoffRaiseQuestionResult
    {
        std::string question_id;
        bool raised_by_linked = false;
    };

    [[nodiscard]] std::expected<ProxyHandoffRaiseQuestionResult, Error> proxy_handoff_raise_question(
        const std::string& daemon_url, const std::string& daemon_token, std::int64_t workspace_id, const std::string& title,
        const std::string& body, const std::string& raised_by_session_id);

    [[nodiscard]] std::expected<bool, Error> proxy_handoff_link_verifies(
        const std::string& daemon_url, const std::string& daemon_token, const std::string& verifier_session_id,
        const std::string& target_session_id);
} // namespace kaarne::Orchestrator
