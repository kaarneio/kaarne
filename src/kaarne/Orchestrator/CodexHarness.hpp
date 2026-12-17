// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The Codex app-server
// protocol core (including the turn/start replies), plus interrupt replies so the
// session adapter can correlate turn/interrupt acknowledgements
// (SessionHarness::begin_interrupt). The tool-result receipt fields are
// deliberately NOT here.

#include "kaarne/Brand.hpp"

#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    struct CodexThreadOptions
    {
        std::string cwd;
        std::string client_version;
        std::optional<std::string> resume_thread_id;
        std::optional<std::string> model;
        // The reasoning effort a role variant asked for, already
        // mapped to Codex's vocabulary (codex_reasoning_effort below). Sent as
        // `effort` on every turn/start (schema 0.160 TurnStartParams: "Override
        // the reasoning effort for this turn and subsequent turns"); thread/start
        // has no such field. nullopt = omit, Codex uses its configured default.
        std::optional<std::string> effort;
        // Keep omission distinct from an explicit empty string. Role composition
        // belongs to the launch resolver, not to the wire protocol.
        std::optional<std::string> base_instructions;
        std::optional<std::string> developer_instructions;
        std::string sandbox = "read-only";
        std::string approval_policy = "never";
        // After Ready send ONE best-effort
        // mcpServerStatus/list {threadId, serverName:"kaarne"} so a Kaarne MCP
        // server that is not configured at all (no startupStatus notification
        // is ever sent for it) is told apart from one that is merely quiet.
        // Off by default: the bare protocol core's wire frames stay unchanged
        // for its existing callers; CodexSessionHarness turns it on. Its answer
        // (or silence, or an error) can never fail or delay the session.
        bool request_mcp_status = false;
        // Opt in only after a session adapter has a decision/UI consumer.
        // Otherwise every server request keeps the existing visible decline.
        // Captures item/commandExecution/requestApproval,
        // item/fileChange/requestApproval, item/permissions/requestApproval
        // and mcpServer/elicitation/request of the open turn of this thread.
        bool capture_approval_requests = false;
        // item/tool/requestUserInput is captured
        // only when this is ALSO set.
        // ON by default -- the codex-requests routes are its human surface
        // (in-memory, answers keyed by question id, secret answers never
        // persisted). Clearing it restores the visible -32601 refusal. The
        // bare core still needs capture_approval_requests (off by default),
        // so a core without a decision consumer is unchanged.
        bool capture_user_input_requests = true;
    };

    // What the thread/start|resume response
    // says the thread really runs with (codex-cli 0.160.0 ThreadStartResponse).
    // Every string is bounded (kMaxInstructionSources entries of
    // kMaxStartFactBytes bytes) and unredacted -- the adapter redacts.
    struct CodexStartFacts
    {
        // `instructionSources`: environment-native paths of the instruction
        // files loaded for the thread (AGENTS.md chain etc.).
        std::vector<std::string> instruction_sources;
        // The APPLIED `approvalPolicy` (a string, or the key of the granular
        // object) and `sandbox` (SandboxPolicy.type). Empty when the response
        // carried none.
        std::string approval_policy;
        std::string sandbox;
    };
    inline constexpr std::size_t kMaxInstructionSources = 32;
    inline constexpr std::size_t kMaxStartFactBytes = 300;
    // The managed Kaarne MCP server's name in the client's config (the launch
    // overrides write `mcp_servers.<key>.*`): the brand seam's one constant.
    inline constexpr std::string_view kKaarneMcpServerName = Brand::kMcpConfigKey;

    // The Kaarne MCP server's startup state, from `mcpServer/startupStatus/
    // updated` notifications and the optional mcpServerStatus/list answer.
    struct CodexMcpObservation
    {
        // starting | ready | failed | cancelled (a notification), or the
        // list's runtimeStatus verbatim (bounded). nullopt = never reported.
        std::optional<std::string> status;
        std::string error;   // the notification's `error` text, bounded, unredacted
        bool listed = false; // an mcpServerStatus/list answer was read
        bool absent = false; // listed, and no `kaarne` server in it (and no status was ever reported)
    };

    enum class CodexEventKind
    {
        Ready,
        TurnStarted,
        TurnCompleted,
        Notification,
        RequestRejected,
        ApprovalRequested,
        Error,
    };

    struct CodexEvent
    {
        CodexEventKind kind;
        std::string method;
        std::string raw_json;
        std::string message;
        // TurnCompleted with status "failed"
        // only -- the provider's own verbatim error text from turn.error
        // (TurnError.message; empty when the app-server sent none). Never
        // redacted here: the transcript projection redacts and caps it.
        std::string error{};
    };

    struct CodexOutput
    {
        std::vector<std::string> writes;
        std::vector<CodexEvent> events;
        struct TurnReply
        {
            std::string request_id;
            bool accepted;
            std::string turn_id;
        };
        // Actual turn/start responses only. turn/started notifications cannot
        // stand in for request acceptance; completion may arrive before it.
        std::vector<TurnReply> turn_replies;
        // Actual turn/interrupt responses only (a result = the
        // app-server accepted the interrupt; an error = it refused it and
        // the turn keeps running). A completion notification is NOT an
        // acknowledgement. Never produced for an interrupt still pending
        // when the core fails -- that outcome stays unknown.
        struct InterruptReply
        {
            std::string request_id;
            bool accepted;
        };
        std::vector<InterruptReply> interrupt_replies;
    };

    // The app-server protocol core, based on the generated
    // Kaarne effort name -> Codex reasoning effort. Schema 0.160
    // types ReasoningEffort as an open string ("advertised by the model": the
    // accepted set is per model, from model/list supportedReasoningEfforts), and
    // Codex's config reference names minimal|low|medium|high. With no
    // `advertised` list (or an empty one) those four are the fixed fallback and
    // pass through verbatim. With the selected model's advertised
    // list (CodexModels.hpp codex_advertised_efforts) the accepted set is
    // EXACTLY that list, verbatim -- xhigh when advertised; max (or any level
    // not advertised) is refused, never clamped. nullopt = not accepted.
    [[nodiscard]] std::optional<std::string> codex_reasoning_effort(
        std::string_view kaarne_effort, const std::vector<std::string>* advertised = nullptr);
    // "minimal, low, medium, high" (or the advertised list) -- for refusal messages.
    [[nodiscard]] std::string codex_reasoning_effort_levels(const std::vector<std::string>* advertised = nullptr);

    // codex-cli 0.157.1 schema. No process, storage, model call or shared global
    // state. The future session adapter must serialize all calls and write each
    // returned frame in order. A failed write/EOF/timeout ends this instance;
    // do not replay an uncertain turn against a new process automatically.
    //
    // Only stdout enters receive(); stderr is diagnostic text. Production
    // wiring, approval UI and transcript projection are separate plan tasks.
    class CodexHarness
    {
      public:
        explicit CodexHarness(CodexThreadOptions options, std::size_t max_frame_bytes = 1024 * 1024);
        ~CodexHarness();
        CodexHarness(const CodexHarness&) = delete;
        CodexHarness& operator=(const CodexHarness&) = delete;

        [[nodiscard]] std::expected<std::string, std::string> initialize();
        // `extra_text` non-empty rides as a SECOND text item
        // after `text` (the daemon's memory context; `text` stays the sender's).
        [[nodiscard]] std::expected<std::string, std::string> start_turn(std::string_view text, std::string_view extra_text = {});
        [[nodiscard]] std::expected<std::string, std::string> interrupt();
        // Protocol seam. `id_json` is the original server request ID as
        // JSON (string or integer); `decision` is accept|decline|cancel.
        // The caller must persist and authorize a decision before this call.
        // A stale, duplicate, or wrong-method reply is refused without bytes.
        [[nodiscard]] std::expected<std::string, std::string> answer_approval(
            std::string_view id_json, std::string_view decision);
        // Answers ANY captured request with
        // `result_json` (the JSON-RPC `result` object as text), validated
        // against that request's method schema (codex-cli 0.160):
        //   command / file change: {"decision": accept|acceptForSession|decline|cancel}
        //   permissions: {"permissions": GrantedPermissionProfile, "scope": turn|session}
        //     -- every granted network flag / path / entry must have been
        //     requested (a grant never exceeds the request);
        //   MCP elicitation: {"action": accept|decline|cancel, "content": object|null,
        //     "_meta": null} -- content only with accept, never for url mode,
        //     and (form mode) only properties the requested schema names;
        //   tool user input: {"answers": {<requested question id>: {"answers": [string...]}}}.
        // Refused without bytes when stale/answered (approval_pending turns
        // false) or when the result does not fit the schema (the request
        // stays pending).
        [[nodiscard]] std::expected<std::string, std::string> answer_request(
            std::string_view id_json, std::string_view result_json);
        // Whether `id_json` (the request ID as
        // JSON text, e.g. `7` or `"srv-1"`) is still a captured, unanswered
        // approval. False once it was answered, declined at turn completion,
        // resolved by the app-server (serverRequest/resolved) or dropped by
        // a failure -- the session adapter reconciles its UI records on it.
        [[nodiscard]] bool approval_pending(std::string_view id_json) const;
        // Answers every captured approval with its method's
        // decline ({"decision":"decline"};: permissions
        // {"permissions":{},"scope":"turn"}, elicitation {"action":"decline",
        // "content":null,"_meta":null}, user input {"answers":{}}) and forgets them (an interrupt must not
        // leave the app-server waiting on a human). One frame per request,
        // in no particular order, for the caller to write; none once the
        // core failed.
        [[nodiscard]] std::vector<std::string> decline_pending_approvals();
        [[nodiscard]] CodexOutput receive(std::string_view bytes);
        // Called by the transport for EOF, write failure or its deadline. This
        // class deliberately owns no clock/thread and cannot enforce a timeout.
        [[nodiscard]] CodexOutput disconnect(std::string_view reason);

        [[nodiscard]] bool ready() const;
        [[nodiscard]] bool failed() const;
        [[nodiscard]] const std::string& thread_id() const;
        [[nodiscard]] const std::string& turn_id() const;
        // The options this core was built with (the effective
        // sandbox/approval policy), and the installed codex-cli version out of
        // the initialize result's userAgent -- empty until initialize is
        // answered, or when the userAgent carries no version token.
        [[nodiscard]] const CodexThreadOptions& options() const;
        // Change the reasoning effort the NEXT turn/start (and
        // every later one) carries. `kaarne_effort` is the Kaarne name; it is
        // mapped through codex_reasoning_effort() and an unknown / empty one
        // clears the option. Returns the previous (Codex-vocabulary) value.
        // Like every call here it must be serialized by the adapter.
        // `advertised`: the model's advertised levels the caller
        // validated against; null = the fixed fallback list.
        std::optional<std::string> set_effort(std::string_view kaarne_effort, const std::vector<std::string>* advertised = nullptr);
        [[nodiscard]] const std::string& cli_version() const;
        // Empty until the thread/start|resume response.
        [[nodiscard]] const CodexStartFacts& start_facts() const;
        [[nodiscard]] const CodexMcpObservation& kaarne_mcp() const;

      private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };
} // namespace kaarne::Orchestrator
