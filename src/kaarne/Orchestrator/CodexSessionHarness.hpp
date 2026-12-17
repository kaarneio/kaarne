// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The Codex SessionHarness:
// one serialized owner of a CodexHarness protocol core per app-server
// process. It covers startup pumping,
// readiness, delivery-outcome opt-in and deadline
// use (owner side in AgentSessionRegistry); begin_interrupt/abandon_interrupt
// are separate additions (the protocol core never wired a Codex interrupt), so a Codex
// interrupt is protocol-only: acknowledged, rejected, or unknown -- never the
// console helper (AgentSessionRegistry::interrupt forces
// InterruptFallback::None for a protocol-pumping adapter).
//
// Contract with its owners (SessionHarness.hpp's thread map):
//   * process reader thread  -> observe_control_output (every stdout chunk,
//     exactly once, in order);
//   * SessionDelivery worker -> pump_protocol (control frames out, startup
//     deadline), prepare_delivery/take_delivery_replies (one unsettled turn),
//     delivery_ready, transport_failed;
//   * transcript-drain thread (FollowUpQueue::note_output) -> observe_output;
//   * interrupt caller (AgentProcess::interrupt) -> begin/abandon_interrupt.
// Every method takes `mutex_` (a LEAF lock) briefly and never performs I/O,
// never blocks, and never calls back into a queue, the registry, storage or
// the process while holding it. Selected by harness key through
// AgentSessionRegistry's make_session_harness factory, never by a caller
// constructing it ad hoc in production code.

#include "kaarne/Orchestrator/CodexHarness.hpp"
#include "kaarne/Orchestrator/SessionHarness.hpp"
#include "kaarne/Orchestrator/ToolResultReceipt.hpp" // ToolResultReceiptDiagnostics

#include <chrono>
#include <cstdint>
#include <deque>
#include <future>
#include <mutex>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator
{
    // One command or file-change approval the
    // app-server is waiting on, as the dashboard sees it -- a bounded,
    // redacted projection, never the raw protocol payload. The raw JSON-RPC
    // id stays private to the adapter (and the core keeps the id it answers).
    // One thing an item/permissions/requestApproval
    // asked for, offered to the human as a separately selectable grant.
    struct CodexPermissionGrantView
    {
        std::string key;   // "network" | "read:<n>" | "write:<n>" | "entry:<n>" -- what a decision's `grant` names
        std::string kind;  // "network" | "read" | "write" | "entry"
        std::string value; // the path (bounded), the entry as JSON (bounded), or "enabled" for network
    };
    // One item/tool/requestUserInput question (bounded; a secret
    // question's answer never reaches the transcript or server.log).
    struct CodexQuestionView
    {
        std::string id;
        std::string header;
        std::string question;
        bool is_other = false;  // free text allowed besides the options
        bool is_secret = false;
        std::vector<std::pair<std::string, std::string>> options; // label, description
    };

    struct CodexApprovalView
    {
        std::string request_id;   // Kaarne handle "codex-approval-<n>", unique across every adapter of this daemon
        // item/commandExecution/requestApproval | item/fileChange/requestApproval |
        // item/permissions/requestApproval | mcpServer/elicitation/request |
        // item/tool/requestUserInput
        std::string method;
        std::string kind;         // "command" | "fileChange" | "permissions" | "elicitation" | "userInput"
        std::vector<std::string> decisions; // what decide_request accepts for this kind
        std::string thread_id;
        std::string turn_id;
        std::string item_id;      // display context only: one item may ask more than once
        std::string approval_id;  // command approvals: distinct callback id (zsh-exec bridge, stdin), may be empty
        std::string command_kind; // command approvals: "command" | "writeStdin" (empty when not sent)
        std::string command;      // redacted, bounded
        std::string cwd;          // bounded
        std::string reason;       // redacted, one line, bounded
        std::string grant_root;   // file approvals: requested write root, bounded
        std::vector<std::string> paths; // file approvals: paths of the item's changes (from item/started), bounded
        std::int64_t started_at_ms = 0;
        // permissions: every grant the request asked for.
        std::vector<CodexPermissionGrantView> grants;
        // elicitation: the MCP server, mode (form|url|openai/form|openaiForm),
        // its prompt (redacted, bounded), form field names, url mode's url and
        // id, and _meta's codex_approval_kind / tool_title when present.
        std::string server_name;
        std::string mode;
        std::string message;
        std::vector<std::string> fields;
        std::string url;
        std::string elicitation_id;
        std::string approval_kind;
        std::string tool_title;
        // userInput: the questions, in request order.
        std::vector<CodexQuestionView> questions;
    };

    struct CodexApprovalSnapshot
    {
        // A fresh token per adapter instance (= per app-server process; a
        // restart builds a new adapter). A decision must echo it.
        std::string generation;
        bool live = false; // false once the transport failed: every decision is refused
        std::vector<CodexApprovalView> requests;
    };

    struct CodexDecisionFailure
    {
        enum class Kind
        {
            InvalidDecision, // not a decision this request's kind takes, or a malformed grant/content/answers
            Stale,           // wrong generation, unknown/answered/invalidated request, or process gone
        };
        Kind kind;
        std::string message;
    };

    class CodexSessionHarness final : public SessionHarness
    {
    public:
        // `startup_timeout` bounds initialize -> thread ready (30 s, the
        // branch's value); the per-turn acceptance deadline is the
        // SessionDelivery owner's (acknowledgement_timeout).
        //
        // `tool_receipt_server` is the exact
        // managed MCP server name whose successful item/completed
        // orchestrator(wait)/build results are observed as tool-result
        // receipts (ToolResultReceipt.hpp). Empty (the default) leaves
        // receipt tracking off: tracks_tool_result_receipts() is false and
        // the session's waits use the ordinary wait window. Production
        // passes kKaarneMcpServerName only through make_session_harness, and
        // only while the instance setting codex_tool_receipts is on
        // (default off).
        explicit CodexSessionHarness(CodexThreadOptions options, std::chrono::milliseconds startup_timeout = std::chrono::seconds(30),
            std::string tool_receipt_server = {});

        // The bound receipt server name (empty = receipt-less),
        // for the drift test that pins it to the injected config key.
        [[nodiscard]] const std::string& tool_receipt_server() const { return receipt_mcp_server_; }

        // Change the reasoning effort the NEXT turn/start of
        // this thread carries (no respawn). Takes the leaf mutex_, so it is
        // race-free against prepare_delivery()'s start_turn(). `kaarne_effort`
        // is a Kaarne level (validated by the caller); returns the previous
        // Codex-vocabulary value (nullopt = the thread default).
        std::optional<std::string> set_effort(std::string_view kaarne_effort, const std::vector<std::string>* advertised = nullptr);

        [[nodiscard]] bool ready_on_start() const override;
        [[nodiscard]] bool delivery_ready() const override;
        [[nodiscard]] bool pumps_protocol() const override { return true; }
        // store_message: the base class's neutral UserMessage envelope.
        [[nodiscard]] std::expected<std::string, Error> encode_message(std::string_view stored) override;
        [[nodiscard]] bool tracks_delivery_outcomes() const override { return true; }
        // Any image (prepare_delivery's own first refusal).
        [[nodiscard]] std::optional<Error> refuses_message(const std::vector<UserImageAttachment>& images) const override;
        [[nodiscard]] std::expected<PreparedDelivery, Error> prepare_delivery(std::string_view stored) override;
        // `memory_context` (already formatted) is the turn's
        // second text input item; the stored text is the first, unchanged.
        [[nodiscard]] std::expected<PreparedDelivery, Error> prepare_delivery_with_memory(
            std::string_view stored, std::string_view memory_context) override;
        [[nodiscard]] std::vector<DeliveryReply> take_delivery_replies() override;
        // The thread core_ opened or resumed (empty before
        // Ready or after a failure) -- Kaarne's own turns only ever start there.
        [[nodiscard]] std::string memory_context_thread() const override;
        // One kaarne_event note{subtype:"memory_context", message} line (the
        // context redacted and bounded), ahead of the turn it rides.
        void note_memory_context(std::string_view context) override;
        // Receipts are parsed on the reader thread (bounded by
        // kMaxToolResultReceipts undrained, beyond which the session fails
        // closed) and drained by the SessionDelivery worker, which settles
        // them in the Store. tool_result_context() is the owned
        // thread/turn snapshot, empty outside an active turn.
        [[nodiscard]] bool tracks_tool_result_receipts() const override;
        [[nodiscard]] std::vector<ToolResultReceiptEvent> take_tool_result_receipts() override;
        [[nodiscard]] std::optional<ToolResultContext> tool_result_context() const override;
        // ignored-frame counters and the newest item/completed
        // on this adapter's thread. A leaf call (mutex_ only).
        [[nodiscard]] ToolResultReceiptDiagnostics tool_result_receipt_diagnostics() const;
        [[nodiscard]] std::size_t observe_output(std::string_view chunk) override;
        void observe_control_output(std::string_view chunk) override;
        [[nodiscard]] std::expected<HarnessInterrupt, Error> begin_interrupt() override;
        void abandon_interrupt(std::string_view id) override;
        [[nodiscard]] std::expected<std::vector<std::string>, Error> pump_protocol(std::chrono::steady_clock::time_point now) override;
        void transport_failed(std::string_view reason) override;
        // Once noted, the process going away
        // (transport_failed with "stdout closed" -> process_exited, or the
        // worker's own "session delivery stopped") is a requested stop, not a
        // failure: the protocol still ends, approvals are still invalidated
        // and every open tool item is still closed (is_error tool_result),
        // but there is NO kaarne_event `error` line and no terminal_failure(),
        // so the board's lastHarnessError stays null. The server.log line
        // reads codex-session-stopped. Any other failure (protocol, backlog,
        // write or acknowledgement error) is still recorded as before, and a
        // death nobody requested (crash, external kill) keeps its error.
        void note_stop_requested() override;

        // Drains the protocol events observed so far (tests; the
        // transcript projection). Bounded with the pending control frames
        // by kBufferedLimit -- an undrained backlog fails the session closed.
        [[nodiscard]] std::vector<CodexEvent> take_events();
        // The transcript projection.
        // Every line is
        // kaarne_event v1 (decoded by Storage/TranscriptEvents), never a Claude shape. Envelope:
        //   {kaarne_event:1, kind, harness:"codex", thread, turn|null,
        //    item|null, seq (monotonic per adapter; a respawned process starts
        //    again at 1), at_ms (provider ms when the frame carried one)|null}
        // kinds:
        //   item/completed agentMessage -> text{role:"assistant", text,
        //     phase:"commentary"|"final"}, one line per item id (deltas are
        //     NOT projected, so they can never duplicate the final text)
        //   thread/tokenUsage/updated  -> usage{call:"codex-usage-<turn>-<n>",
        //     input_uncached = last.input - cached - cacheWrite (Codex's
        //     inputTokens INCLUDES the cached part), cache_read, cache_write,
        //     output, reasoning_output, cumulative_total, context_window}; one
        //     per distinct running total (a model call)
        //   item/started|completed of mcpToolCall|commandExecution|fileChange|
        //     dynamicToolCall -> tool_call{id:item id, name, input, paths[]
        //     (fileChange)} / tool_result{id, is_error = status != completed,
        //     text}; mcp__<server>__<tool> | Bash {command} | Edit/Write/Delete
        //     {file_path:changes[0].path, changes} | <namespace__>tool; a
        //     completed item with no projected start gets its tool_call first;
        //     arguments and outputs redacted and bounded; once per item id
        //   every turn ends in EXACTLY ONE turn_end
        //     (every one closes and counts a turn; the outcome is kept apart):
        //     success     turn_end{outcome:"success", requested_by:"provider", answer}
        //     interrupted turn_end{outcome:"interrupted", requested_by:"kaarne"
        //                 (Kaarne sent turn/interrupt for it) | "provider", answer}
        //     error       turn_end{outcome:"error", requested_by:"provider", answer,
        //                 error{message (provider text, redacted + capped)}, source}
        //   An interrupt Kaarne requested is never an error: once begin_interrupt
        //   succeeded for a turn, a non-retrying `error` notification or a
        //   turn/completed status "failed" for THAT turn projects as
        //   interrupted (the provider text goes to server.log only). The mark is
        //   dropped when the app-server refuses the interrupt or the turn ends.
        //   A non-retrying `error` notification ends its turn right away; the
        //   turn/completed that follows for the same turn adds no second turn_end.
        //   item/completed plan | contextCompaction | webSearch |
        //     collabAgentToolCall | subAgentActivity -> ONE note{subtype:
        //     "item_note", item_type, message (redacted, one line, <=
        //     kItemNoteBytes)} per item id; userMessage (Kaarne's own prompt
        //     echoed) is dropped with one server.log line per item id;
        //     reasoning is excluded deliberately (no line, no log)
        //   other notes (turn_started_by_codex, mcp_server_recovered, the
        //     approval_* outcome lines) -> note{subtype, message, ...}
        //   errors that end no turn by themselves -> error{scope:"session"
        //     (transport loss: subtype process_exited | transport_failed | ...,
        //     with the active turn, if any; mcp_server_failed | absent) |
        //     "request" (request_declined), subtype, message, ...}
        // A failed turn leaves one server.log line too (written after the leaf
        // lock is released). The provider answered, so the delivery attempt
        // stays 'accepted'; the core is Idle again, so the session takes the
        // next message.
        // Draining it also releases the retained protocol events (see
        // take_events): the transcript drain is their production consumer.
        // Produced on the reader thread inside observe_control_output,
        // bounded by kTranscriptLimit undrained (beyond which the session
        // fails closed, like the event backlog).
        [[nodiscard]] std::string take_transcript_output() override;
        // Raw app-server frames are redacted (SecretRedaction.hpp)
        // before they are persisted; one server.log line per frame that had a
        // secret removed (counts only).
        [[nodiscard]] std::string filter_persisted_output(std::string_view chunk, bool final) override;
        // The thread the app-server opened or resumed; empty before Ready.
        [[nodiscard]] std::string thread_id() const;
        // What this session actually runs with -- the
        // sandbox/approval policy it was started with and the installed
        // codex-cli version the app-server reported (empty until initialize
        // is answered / when the userAgent has no version).
        struct EffectivePolicy
        {
            std::string approval_policy;
            std::string sandbox;
            std::string cli_version;
        };
        [[nodiscard]] EffectivePolicy effective_policy() const;
        [[nodiscard]] std::optional<HarnessLaunchFacts> launch_facts() const override;

        // What the app-server said about the
        // thread it opened -- the session JSON's codexInstructionSources,
        // codexMcp and codexPolicy.applied*. Live adapter only (no column:
        // an exited row shows null). All strings are one-line and bounded;
        // `mcp_error` is also credential-redacted.
        struct StartObservation
        {
            bool thread_opened = false;                      // false until the thread/start|resume response
            std::vector<std::string> instruction_sources;    // result.instructionSources
            std::string applied_approval_policy;             // result.approvalPolicy
            std::string applied_sandbox;                     // result.sandbox.type
            // The Kaarne MCP server: starting|ready|failed|cancelled (startupStatus
            // notification), the mcpServerStatus/list runtime state, or "absent"
            // (the list answered with no `kaarne` server); empty = nothing reported.
            std::string mcp_kaarne;
            std::string mcp_error;
        };
        [[nodiscard]] StartObservation start_observation() const;

        // This adapter's terminal failure, once
        // fail_locked ran -- the same message/turn its kaarne_event `error`
        // transcript line carries, and when it happened ("YYYY-MM-DD
        // HH:MM:SS" UTC). The board's lastHarnessError shows it while the
        // adapter is alive, independent of the transcript scan window
        // (Storage::kHarnessErrorRecentChunks). nullopt while healthy.
        struct TerminalFailure
        {
            std::string message;
            std::string turn_id;
            std::string at;
        };
        [[nodiscard]] std::optional<TerminalFailure> terminal_failure() const;

        // The command/file-change approval bridge.
        // This adapter turns CodexThreadOptions::capture_approval_requests on:
        // item/commandExecution/requestApproval and item/fileChange/
        // requestApproval of the open turn wait for a human decision instead
        // of the immediate -32601 decline (every other server request keeps
        // it, with its request_declined line). It also adds
        // item/permissions/requestApproval and mcpServer/elicitation/request
        // and item/tool/requestUserInput (capture_user_input_requests
        // is on by default; clearing it restores the -32601); see decide_request.
        //
        // Record key: the registry session id (the caller found this adapter
        // through AgentSessionRegistry::session_harness), generation(), the
        // thread and turn the request named, and the JSON-RPC id (the core's
        // key). request_id is only the URL-safe handle for that record.
        //
        // decide_approval queues {"id":<original id>,"result":{"decision":
        // accept|acceptForSession|decline|cancel}} into the control frames the SessionDelivery worker
        // drains through pump_protocol -- this method never writes the pipe.
        // Exactly one decision wins; a duplicate, a wrong generation, or a
        // request already invalidated is Stale.
        //
        // Invalidation (every pending request, each with a
        // kaarne_event note approval_invalidated transcript line):
        //   turn/completed (any status) -> the core declines on the wire;
        //   begin_interrupt             -> declined on the wire (queued);
        //   serverRequest/resolved      -> dropped (the app-server resolved it);
        //   transport failure / process exit / delivery stop -> dropped
        //     (nothing can be written any more).
        // A new process means a new adapter with a new generation, so a late
        // decision can never reach a replacement process.
        //
        // Outcome lines (kaarne_event note, subtype approval_requested |
        // approval_accepted | approval_declined | approval_invalidated) ride
        // the transcript stream (take_transcript_output), so replay shows them.
        //
        // Both are leaf calls under mutex_ (no I/O, no registry/queue/storage
        // call while held); decide_approval writes its server.log line after
        // releasing it. Lock order seen from an HTTP route: Server
        // dispatch_mutex_ -> AgentSessionRegistry::mutex_ (released inside
        // session_harness()) -> this adapter's mutex_ (leaf).
        [[nodiscard]] const std::string& generation() const { return generation_; }
        [[nodiscard]] CodexApprovalSnapshot pending_approvals() const;
        [[nodiscard]] std::expected<void, CodexDecisionFailure> decide_approval(
            std::string_view generation, std::string_view request_id, std::string_view decision);
        // The general form. `body` is the
        // decide route's JSON body; decide_approval(g, r, d) is
        // decide_request(g, r, {"decision": d}). Per kind:
        //   command | fileChange: decision accept|acceptForSession|decline|cancel
        //     -> {"decision": <decision>}
        //   permissions: decision accept + grant:[keys from the view's grants]
        //     (+ scope turn|session, default turn) -> {"permissions": <ONLY the
        //     selected grants>, "scope"}; decision decline -> nothing granted
        //   elicitation: decision accept (+ content: object, form fields only;
        //     none for url mode) | decline | cancel -> {"action", "content", "_meta": null}
        //   userInput: decision accept + answers:{<question id>: [string...] | string}
        //     (an option label unless the question allows free text) | decline
        //     -> {"answers": {<id>: {"answers": [...]}}};: an
        //     accept answers EVERY listed question (a missing or unknown id is
        //     InvalidDecision, nothing written)
        // Anything else is InvalidDecision and leaves the request pending.
        // Transcript lines name decisions, grant keys, content field names
        // and answered question ids -- never content values.
        // the userInput accepted line carries `answers` {<id>: answer text,
        // redacted and bounded} with "[redacted:user-input-answer]" for an
        // isSecret question; a secret answer is remembered (in memory only)
        // and scrubbed from every later persisted raw frame, transcript line
        // and server.log line of this adapter -- it reaches only the child's stdin.
        [[nodiscard]] std::expected<void, CodexDecisionFailure> decide_request(
            std::string_view generation, std::string_view request_id, const nlohmann::json& body);
        static constexpr std::size_t kMaxApprovalPaths = 20;

    private:
        // The first failure leaves one kaarne_event `error`
        // line (scope session, subtype `subtype`) and one server.log line.
        void fail_locked(std::string_view reason, std::string_view subtype = "transport_failed");
        [[nodiscard]] std::expected<std::vector<std::string>, Error> pump_protocol_locked(std::chrono::steady_clock::time_point now);
        void flush_pending_logs();
        void observe_control_output_locked(std::string_view chunk);
        // `error` is the provider's TurnError object (nullptr = none): its codexErrorInfo becomes
        // the turn_end's error.code / error.http_status.
        void project_turn_error_locked(std::string_view source, const std::string& turn_id, const std::string& provider_message,
            const nlohmann::json* error = nullptr);
        // All three run under mutex_ on the reader thread.
        void project_event_locked(const CodexEvent& event);
        void project_turn_finished_locked(const CodexEvent& event);
        // A server request the core declined (-32601) becomes a
        // kaarne_event error line (scope request) plus one server.log line.
        void project_request_declined_locked(const CodexEvent& event);
        // item/started and item/completed of a tool-shaped
        // item (mcpToolCall, commandExecution, fileChange, dynamicToolCall)
        // become kaarne_event tool_call / tool_result transcript lines.
        void project_tool_item_locked(const nlohmann::json& params, bool completed);
        // The non-tool, non-message item kinds of the table above.
        void project_other_item_locked(const nlohmann::json& params, bool completed);
        void append_transcript_line_locked(const nlohmann::json& line);
        // A kaarne_event v1 line with its
        // envelope filled (see take_transcript_output); `turn` / `item` empty
        // -> null, `at_ms` <= 0 -> null. Bumps event_seq_.
        [[nodiscard]] nlohmann::json kaarne_event_locked(
            std::string_view kind, std::string_view turn, std::string_view item = {}, std::int64_t at_ms = 0);
        // Once the thread is open, log what it really runs
        // with (once) and, when the Kaarne MCP server failed or is absent, leave
        // ONE kaarne_event error line (scope session, subtype mcp_server_failed |
        // mcp_server_absent) plus one server.log line. A ready / starting /
        // cancelled / unreported server produces no line. Runs under mutex_
        // after every chunk the core consumed (a startupStatus notification or
        // the mcpServerStatus/list answer may arrive before or after Ready).
        void project_start_observability_locked();
        // All under mutex_.
        struct PendingApproval
        {
            CodexApprovalView view;
            std::string rpc_key; // the JSON-RPC id as JSON text (7 vs "7" stay distinct) -- the core's key
            // The raw (unbounded) values behind the view's
            // bounded projection, used to build the answer.
            std::vector<std::pair<std::string, std::string>> grant_values; // grant key -> its JSON value (path / entry)
            struct Question
            {
                std::string id;
                bool is_other = false;
                bool is_secret = false;          // Its answer is scrubbed from everything persisted
                std::vector<std::string> labels; // raw option labels
            };
            std::vector<Question> questions;
        };
        // Builds the JSON-RPC result for `approval` from the decide body, or
        // an InvalidDecision message. `secrets` receives the
        // answer strings of the request's isSecret questions.
        [[nodiscard]] static std::expected<std::string, std::string> build_result(const PendingApproval& approval,
            const nlohmann::json& body, nlohmann::json& note_fields, std::vector<std::string>& secrets);
        // pending_logs_ handed to the caller (written after
        // mutex_ is released), with every secret user-input answer scrubbed.
        [[nodiscard]] std::vector<std::string> take_pending_logs_locked();
        void project_approval_requested_locked(const CodexEvent& event);
        // Drops every record the core no longer holds (answered at turn
        // completion, resolved by the app-server), one invalidated line each.
        void reconcile_approvals_locked(std::string_view cause, std::string_view message);
        // Drops every record (process loss / interrupt), one invalidated line each.
        void invalidate_approvals_locked(std::string_view cause, std::string_view message);
        void append_approval_note_locked(const CodexApprovalView& view, std::string_view subtype, std::string_view message,
            std::string_view cause = {}, const nlohmann::json* extra = nullptr);
        void remember_file_change_paths_locked(const nlohmann::json& item);

        mutable std::mutex mutex_; // leaf; guards everything below (receipt_mcp_server_ and generation_ are const)
        const std::string receipt_mcp_server_;
        const std::string generation_;
        std::vector<PendingApproval> approvals_; // insertion order; bounded by the core's 64
        // Every form (raw, JSON-escaped, doubly escaped) of each
        // secret user-input answer decided on this adapter. In memory only,
        // for this app-server process's life; scrubbed from the persisted raw
        // frames, the transcript projection and server.log lines. Bounded
        // (oldest dropped first, see CodexSessionHarness.cpp kMaxSecretForms).
        std::vector<std::string> secret_forms_;
        // fileChange item id -> its change paths (item/started), so a file
        // approval can show what it would touch. Bounded; cleared per turn.
        std::deque<std::pair<std::string, std::vector<std::string>>> file_change_paths_;
        CodexHarness core_;
        std::chrono::milliseconds startup_timeout_;
        std::optional<std::chrono::steady_clock::time_point> deadline_;
        bool started_ = false;
        std::optional<Error> failure_;
        std::optional<TerminalFailure> terminal_failure_; // Set with failure_ by fail_locked
        bool stop_requested_ = false;                     // note_stop_requested() ran
        std::vector<std::string> writes_;
        std::vector<CodexEvent> events_;
        std::vector<DeliveryReply> delivery_replies_;
        // Outstanding turn/interrupt requests by id. Cleared (promises broken
        // -> Unknown) when the protocol fails; a late or unknown reply
        // creates no state.
        std::unordered_map<std::string, std::promise<InterruptAcknowledgement>> pending_interrupts_;
        std::vector<ToolResultReceiptEvent> tool_result_receipts_;
        std::size_t pending_tool_receipts_ = 0;
        ToolResultReceiptDiagnostics receipt_diagnostics_;
        std::size_t buffered_bytes_ = 0;
        static constexpr std::size_t kBufferedLimit = 4 * 1024 * 1024;
        // Projection state (all guarded by mutex_).
        std::string transcript_;                  // projected lines awaiting take_transcript_output
        // Partial raw line withheld by filter_persisted_output; touched by the
        // process reader thread only (no lock).
        std::string persist_carry_;
        static constexpr std::size_t kPersistCarryLimit = 2 * 1024 * 1024;
        std::deque<std::string> recent_messages_; // agentMessage item ids already projected (bounded)
        // Tool item ids whose tool_call / tool_result line was already
        // projected (bounded, like recent_messages_): a repeated notification
        // for the same item id adds nothing.
        std::deque<std::string> tool_items_started_;
        std::deque<std::string> tool_items_ended_;
        std::int64_t last_usage_total_ = -1;     // totalTokens of the last projected usage update
        std::uint64_t usage_sequence_ = 0;
        std::uint64_t event_seq_ = 0;            // The kaarne_event `seq` of the last projected line
        bool start_logged_ = false;               // The applied-policy server.log line was queued
        // Which MCP problem episode's error line is on the transcript
        // (None = no open episode). Cleared by the recovery line, so the next problem starts a new episode.
        enum class McpProblem
        {
            None,
            Absent,
            Failed
        };
        McpProblem mcp_problem_projected_ = McpProblem::None;
        std::string error_turn_;                  // turn id whose provider error was already projected
        // The turn Kaarne sent turn/interrupt for (begin_interrupt), until
        // the app-server refuses that interrupt or the turn ends; and the
        // provider text of an `error` notification held back for it.
        std::string interrupt_requested_turn_;
        std::string held_error_message_;
        // item ids of the noted / dropped item kinds already handled (bounded).
        std::deque<std::string> other_items_;
        std::vector<std::string> pending_logs_;   // server.log lines, written by the caller AFTER mutex_ is released
        std::string turn_answer_;                 // last non-commentary agent text of the open turn
        static constexpr std::size_t kTranscriptLimit = 4 * 1024 * 1024;
        static constexpr std::size_t kRecentMessages = 64;
        static constexpr std::size_t kRecentToolItems = 256;

    public:
        static constexpr std::size_t kItemNoteBytes = 500; // one item_note message, after redaction
    };
} // namespace kaarne::Orchestrator
