// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The ONE
// shared reader for persisted transcript lines. Every reader of
// agent_transcript_event bodies (TranscriptParsing's turns/outline,
// TranscriptCounters' close probe, UsageIngest, ToolCallIngest,
// find_last_harness_error, the v56 counter backfill) decodes a line here
// instead of carrying its own Claude-shape JSON walk.
//
// ONE in-memory event type, two decoders:
//   - a line WITHOUT a top-level `kaarne_event` field is Claude stream-json
//     (claude-code's own stdout, plus the Kaarne-native kaarne_* lines and the
//     Claude-shaped lines the Codex adapter wrote before the harness-neutral schema,
//     still read from older transcripts). Its meaning is
//     exactly what the readers gave it before this module existed;
//   - a line WITH `kaarne_event` is the harness-neutral schema
//     Version 1 is
//     decoded; any other value (a higher version, a non-integer) is surfaced
//     raw as Kind::unrecognized and counted, never guessed at.
// Claude can later move onto kaarne_event without a redesign: the event
// type below is not Claude-shaped, Claude stream-json is just one decoder.
//
// FIDELITY. The pre-module readers did not all react the same way to a
// malformed Claude line (a wrong-typed field threw inside one reader's
// try/catch and was skipped by another's type check). To keep every
// reader's behaviour byte-identical, the Claude decoder never decides that
// itself: fields whose type the producer does not guarantee carry a
// FieldState (absent / ok / wrong_type), a content block that is not an
// object or whose `type` is not a string becomes Kind::malformed_block, and
// each reader applies its own historical rule. The golden fixtures in
// tests/fixtures/transcripts pin this.
//
// No I/O, no locks, no shared state: safe on any thread.

#include "kaarne/Storage/CompactBoundary.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage::TranscriptEvents
{
    inline constexpr std::int64_t kKaarneEventVersion = 1;

    enum class LineFormat
    {
        not_json,           // empty, unparseable, or a JSON value that is not an object
        claude_stream_json, // no top-level kaarne_event field
        kaarne_event_v1,
        kaarne_event_other,  // kaarne_event present but not 1: one Kind::unrecognized event, raw
    };

    enum class FieldState
    {
        absent,
        ok,
        wrong_type,
    };

    // A string field the producer may have omitted or mistyped.
    struct TextField
    {
        FieldState state = FieldState::absent;
        std::string value; // set only when state == ok

        [[nodiscard]] bool ok() const { return state == FieldState::ok; }
        [[nodiscard]] bool wrong_type() const { return state == FieldState::wrong_type; }
        // value() semantics of the old readers: absent -> fallback, ok -> the string.
        [[nodiscard]] std::string value_or(std::string_view fallback) const { return ok() ? value : std::string(fallback); }
    };

    enum class Kind
    {
        user_message,     // a prompt delivered to the agent (kaarne_user_message; kaarne_event text role=user)
        text,             // assistant prose (an assistant text block; kaarne_event text)
        tool_call,        // a tool call starts (tool_use block; kaarne_event tool_call)
        tool_result,      // a tool call ends (tool_result block; kaarne_event tool_result)
        usage,            // one model call's token usage (assistant message.usage; kaarne_event usage)
        turn_end,         // a turn ended (Claude `result`; kaarne_event turn_end)
        error,            // a harness/provider error (kaarne_event error)
        note,             // a harness note (kaarne_event note)
        compact_boundary, // Claude system/compact_boundary
        user_echo,        // Claude `type:"user"` line: opens its tool_result blocks
        malformed_block,  // Claude content block that is not an object / has a non-string type
        unrecognized,     // kaarne_event line this reader will not interpret: raw + reason
    };

    enum class TurnOutcome
    {
        success,
        error,
        interrupted,
    };

    struct UsageCounts
    {
        std::string call_id; // dedupe key: Claude message.id, kaarne_event `call`; "" = none
        std::int64_t input_uncached = 0;
        std::int64_t cache_write = 0; // Claude cache_creation_input_tokens
        std::int64_t cache_read = 0;
        std::int64_t output = 0;
        std::int64_t reasoning_output = 0;   // kaarne_event only
        std::int64_t cumulative_total = -1;  // kaarne_event only, -1 = absent
        std::int64_t context_window = -1;    // kaarne_event only, -1 = absent
        bool main_thread = true;             // Claude: parent_tool_use_id absent or null
    };

    struct Event
    {
        Kind kind = Kind::unrecognized;
        bool from_kaarne_event = false; // decoded from a kaarne_event line (else Claude stream-json)

        // user_message / text: `text`. error / note: `text` is the message.
        TextField text;
        std::string role;  // text: "assistant" | "user" (kaarne_event); Claude text blocks are "assistant"
        std::string phase; // kaarne_event text: "commentary" | "final" | ""

        // tool_call: id, name, input (dumped JSON, nullopt = no `input`),
        // file_path (input.file_path when input is an object), paths.
        // tool_result: id (Claude tool_use_id), is_error, content (dumped JSON).
        TextField id;
        TextField name;
        std::optional<std::string> input_json;
        bool input_is_object = false;
        TextField file_path;
        std::vector<std::string> paths;
        FieldState is_error_state = FieldState::absent;
        bool is_error = false;
        std::optional<std::string> content_json;

        // user_echo (Claude): message.content is an array.
        bool has_content_array = false;

        UsageCounts usage;

        // turn_end. A Claude result's outcome is derived (subtype
        // "interrupted" -> interrupted, is_error true -> error, else success)
        // for display only: every Claude result still ends a turn.
        TurnOutcome outcome = TurnOutcome::success;
        bool local_command = false;        // Claude result carrying a string local_command (/compact, /clear)
        std::int64_t output_tokens_total = 0; // Claude result usage.output_tokens (0 = absent)
        std::string answer;
        std::string requested_by; // kaarne_event: "kaarne" | "provider" | "user" | ""
        std::string error_code;   // kaarne_event turn_end error.code

        // error / note / turn_end: subtype, scope, item_type and the turn id.
        std::string subtype;
        std::string scope;
        std::string item_type;
        TextField turn_id; // Claude `turnId`, kaarne_event `turn`

        CompactBoundary compact;

        // unrecognized: why, and the line verbatim.
        std::string reason; // "unknown_version" | "unknown_kind" | "missing_field"
        std::string raw;

        // Claude: the line's own top-level `type` (also for lines that yield
        // no event, see DecodedLine::claude_type). kaarne_event: its `kind`.
        std::string type;
    };

    struct DecodedLine
    {
        LineFormat format = LineFormat::not_json;
        std::int64_t version = 0;       // kaarne_event value when it is an integer
        std::string claude_type;        // Claude: top-level `type` ("" when absent)
        bool claude_type_wrong = false; // Claude: `type` present but not a string (every reader skipped such a line)
        std::vector<Event> events;
    };

    // Decodes one NDJSON line (no trailing newline needed; surrounding JSON
    // whitespace is fine). Never throws.
    [[nodiscard]] DecodedLine decode_line(std::string_view line);

    // Splits a reassembled byte stream into lines. `buffer` carries the
    // trailing partial line between calls (the same contract every reader's
    // own `buf` had); empty lines are dropped.
    class LineAssembler
    {
    public:
        // Appends `chunk` and returns every complete line it finished.
        [[nodiscard]] std::vector<std::string> feed(std::string_view chunk);
        [[nodiscard]] const std::string& pending() const { return buffer_; }

    private:
        std::string buffer_;
    };

    // Counts what decode_line saw, for a caller that reports it.
    struct DecodeStats
    {
        std::int64_t lines = 0;
        std::int64_t claude_lines = 0;
        std::int64_t kaarne_event_lines = 0;
        std::int64_t unrecognized = 0; // unknown version / kind / missing field

        void add(const DecodedLine& line);
    };

    // ---- Shared meanings (the ONE place a reader asks them) ----

    // Whether a turn_end closes (and counts) a turn for parse_turns_from_window,
    // the counters, usage reconciliation, ToolCallIngest and the backfill.
    // A Claude `result` always does, whatever its subtype or is_error
    // (unchanged; a local_command result is each reader's own rule).
    // EVERY
    // kaarne_event turn_end closes and counts a turn, whatever its outcome
    // (success / error / interrupted) -- the outcome stays on the event and
    // in lastTurnOutcome, never in turnCount. This replaces an earlier
    // mirror in which an error outcome did not count. The ONE place the rule lives
    // (the JS twin is web/lib/transcriptEvents.js kaarneTurnEndCloses).
    [[nodiscard]] bool turn_end_closes_turn(const Event& event);

    // Byte markers for the cheap pre-parse scans. Inside a JSON string the
    // closing quote is escaped, so these only match a real key/value.
    inline constexpr std::string_view kClaudeTurnCloseMarker = "\"result\"";
    inline constexpr std::string_view kKaarneTurnEndMarker = "\"turn_end\"";
    inline constexpr std::string_view kKaarneEventMarker = "\"kaarne_event\"";
    inline constexpr std::string_view kClaudeResultTypeMarker = "\"type\":\"result\"";

    // find_last_harness_error's line rule (no Claude-shape error line
    // is read any more): a kaarne_event v1 line is decoded:
    // an `error` event, or a turn_end whose outcome is error.
    [[nodiscard]] bool line_is_harness_error(std::string_view line);
    // A later line that means "a later turn completed", which clears the
    // card's error: a Claude `"type":"result"` marker (as before), or a
    // kaarne_event v1 turn_end with outcome success or interrupted.
    [[nodiscard]] bool line_clears_harness_error(std::string_view line);

    // The board's two Codex reads of a single
    // transcript line (AgentSessionJson's lastHarnessError / lastTurnOutcome),
    // decoded here instead of as Claude shapes.

    // lastHarnessError's view of a line find_last_harness_error returned: the
    // message and the turn id ("" when none). kaarne_event v1 only: an `error`
    // event's message, or an error-outcome turn_end's error.message. nullopt
    // when the line has no message string.
    struct HarnessErrorView
    {
        std::string message;
        std::string turn_id;
    };
    [[nodiscard]] std::optional<HarnessErrorView> harness_error_of(std::string_view line);

    // A Codex turn-OUTCOME line, and what it says (find_last_codex_turn_outcome
    // + lastTurnOutcome). Claude shape, exactly the rule: any `result`
    // (outcome interrupted when subtype is "interrupted", error when is_error,
    // else success). kaarne_event v1: any turn_end (subtype "success" | "interrupted"
    // | "turn_failed" for the three outcomes), or an `error` with subtype
    // process_exited / transport_failed and a non-empty `turn` (outcome error).
    struct TurnOutcomeView
    {
        std::string outcome; // "success" | "error" | "interrupted"
        std::string subtype;
        std::optional<std::string> turn_id; // nullopt = the line names no turn
    };
    [[nodiscard]] std::optional<TurnOutcomeView> turn_outcome_of(std::string_view line);
    // Cheap byte prefilter first (a Claude result type marker, or the
    // kaarne_event key), then turn_outcome_of.
    [[nodiscard]] bool line_is_turn_outcome(std::string_view line);
    // ---- Model API errors in Claude stream-json ----
    //
    // What claude-code 2.1.322 really writes to stdout (captured against a local stub, fixtures
    // tests/fixtures/transcripts/claude_api_error_*.ndjson): per retry one `system`/`api_retry` line, then an
    // `assistant` line (model "<synthetic>", `is_api_error_message:true`, `error` label, `api_error_status`), then the
    // turn's `result` line (`is_error:true`, subtype still "success", `api_error_status`, `result` = the text). The
    // result line carries NO `api_error` class label in this version; the class labels live on api_retry and on the
    // assistant line. The result line is the moment the harness gave up.
    enum class ApiErrorClass
    {
        overloaded,  // 529
        server,      // 408 / 5xx other than 529
        network,     // no status; connection error / timeout text
        rate_limit,  // 429 that is not a usage cap
        usage_cap,   // "You've reached your ... limit" (the CLI labels it rate_limit, status 429)
        auth,        // 401 / 403, "OAuth session expired", "Not logged in"
        bad_request, // 400 / 404 / 413 / 422, "Prompt is too long"
        unknown,
    };

    // "overloaded" | "server" | "network" | "rate_limit" | "usage_cap" | "auth" | "bad_request" | "unknown".
    [[nodiscard]] std::string_view api_error_class_name(ApiErrorClass cls);

    struct ApiError
    {
        ApiErrorClass cls = ApiErrorClass::unknown;
        std::int64_t status = 0; // HTTP status; 0 = none known
        std::string text;        // the error text, at most kApiErrorTextMax bytes (cut on a UTF-8 boundary)
    };
    inline constexpr std::size_t kApiErrorTextMax = 300;

    // The API error a Claude stream-json line reports, or nullopt for any other line (a normal result, a
    // non-API failure such as error_max_turns, malformed or kaarne_event input).
    //   - `result` line: is_error is not false, and it has an integer `api_error_status`, or its text starts with
    //     "API Error" (an older CLI that lacks the status field), or is_error is true and the text is a known
    //     auth / network / bad-request text ("Not logged in", "Connection error", "Prompt is too long").
    //   - `assistant` line with `is_api_error_message:true`: the same error, text from its content blocks.
    // Class order: a usage-cap text (status 0 or 429) first, then the status, then the text, then the CLI's own
    // `error` label.
    [[nodiscard]] std::optional<ApiError> api_error_of(std::string_view line);

    // The API error a Codex kaarne_event v1 line reports, or
    // nullopt for any other line (a Claude line too).
    //   - turn_end with outcome error: the provider failed the turn. Text = error.message, error.code = the
    //     app-server's codexErrorInfo label (older lines have none).
    //   - `error` with subtype transport_failed naming a turn: the app-server connection failed mid-turn -> network.
    // Class order: the shared rules above, with three Codex texts first: "quota" ->
    // usage_cap ("You've hit your usage limit" already is one), "not supported" (the model) -> bad_request, "at
    // capacity" -> overloaded; the codexErrorInfo label only when the text says nothing.
    [[nodiscard]] std::optional<ApiError> codex_api_error_of(std::string_view line);

    // One `{"type":"system","subtype":"api_retry",...}` line: the harness is retrying inside the turn.
    struct ApiRetry
    {
        std::int64_t attempt = 0;
        std::int64_t max_retries = 0;
        std::int64_t retry_delay_ms = 0;
        std::int64_t status = 0; // error_status; 0 = none
        std::string error;       // the CLI's label: overloaded | rate_limit | authentication_failed | server_error | ...
        ApiErrorClass cls = ApiErrorClass::unknown;
    };
    // nullopt unless the line is a system/api_retry line. A missing number reads 0.
    [[nodiscard]] std::optional<ApiRetry> api_retry_of(std::string_view line);
} // namespace kaarne::Storage::TranscriptEvents
