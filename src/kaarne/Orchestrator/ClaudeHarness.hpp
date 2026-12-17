// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Wires the spawn of `claude -p --output-format
// stream-json --resume <id>` specifically; AgentProcess::spawn
// (ProcessSupervisor.hpp) is a generic command-line spawner and
// stays a harness-agnostic byte-pipe primitive on purpose; this is the one
// small, Claude-Code-specific piece that decides WHAT command line to
// spawn. This header is the Claude Code side of SessionHarness
// (SessionHarness.hpp): the command line/argv builders and
// the stream-json frame encode/parse helpers below are what the Claude
// adapter (ClaudeSessionHarness, make_claude_session_harness() in
// SessionHarness.cpp) speaks; a second harness (Codex) is another
// SessionHarness implementation, not a variant of this file. WHICH
// harness a session runs, and its auth modes, is HarnessRegistry's
// in-code registry (HarnessRegistry.hpp: an in-code
// registry, never a DB row) — not this header's concern.

#include "kaarne/Orchestrator/LaunchInstructions.hpp" // ResolvedLaunchInstructions (the foreign-dir section rides instructions.developer)
#include "kaarne/Orchestrator/UserMessage.hpp" // UserImageAttachment
#include "kaarne/Platform/Process.hpp"           // CommandSpec

#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    // Builds the exact command line handed to AgentProcess::spawn.
    // `resume_session_id`, when given, is Claude Code's OWN external
    // session id — Storage::AgentSessionRow::external_session_id, a
    // DIFFERENT identity namespace than AgentSessionRegistry's own
    // session_id (see AgentSessionStore.hpp's header comment on that
    // split) — not this session's own id. nullopt/empty spawns a fresh
    // session instead of resuming one.
    //
    // `--input-format stream-json` is included alongside
    // `--output-format stream-json` deliberately, not just because it was
    // asked for symmetrically: without it, `-p` reads one prompt and
    // exits after a single turn, which would make the follow-up queue
    // (FollowUpQueue.hpp) pointless — there would be no live process left
    // to write a follow-up into. This pairing is inferred from Claude
    // Code's/the Claude Agent SDK's documented stream-json bidirectional
    // mode, NOT independently verified end-to-end —
    // flagged honestly rather than silently asserted.
    //
    // `model`, `permission_mode`, and `effort` are the provider-
    // picker selections, passed straight through as `--model`/
    // `--permission-mode`/`--effort` — all three are real, documented
    // Claude Code CLI flags (the valid values of effort are
    // low/medium/high/xhigh/max). nullopt/empty omits any of the three
    // and lets the CLI fall back to its own configured default — never
    // fabricate a value the caller didn't actually choose.
    //
    // permission_mode has SIX real values, not the four this project
    // originally wired into providerPicker.js's own picker (default,
    // acceptEdits, plan, bypassPermissions) — `auto` (a classifier
    // reviews each action and auto-approves what it judges safe,
    // auto-blocks the rest) and `dontAsk` (auto-DENIES anything that
    // would have prompted; only pre-approved/read-only actions run) are
    // both real, distinct modes this harness passes through unchanged
    // like any other value — it has no opinion on which modes exist,
    // that vocabulary lives in the picker.
    //
    // `enable_permission_prompts`
    // (launch-time opt-in, default OFF, not wired into every
    // session) appends `--permission-prompt-tool
    // mcp__<key>__permission_prompt` (Brand::mcp_tool_name) — the confirmed contract —
    // pointing the CLI at Kaarne's own registered tool. When true AND `permission_mode` is nullopt/empty, this
    // ALSO defaults permission_mode to "default": "default" is the one
    // value known to
    // route a risky call through --permission-prompt-tool at all — an
    // explicit pick to make the opt-in actually work out of the box, not
    // a guess. An explicit `permission_mode` the caller DID choose (e.g.
    // "plan", "bypassPermissions") is never overridden — bypassPermissions
    // simply never prompting is the CLI's own real semantics, not a bug
    // this flag should fight.
    //
    // `system_prompt`:
    // appends `--system-prompt <value>`, REPLACING the harness's own
    // default entirely (`--append-system-prompt` is the append-shaped
    // sibling flag, real per `claude --help`, deliberately not used here —
    // this is a full swap, not an addition). A small
    // local model fed Claude Code's own
    // default prompt — written for Claude's own agentic capabilities —
    // can ignore the actual user message and ramble about an unrelated
    // topic instead; the intent is "only ever for
    // local models," never a blanket override, hence a per-endpoint field
    // (EndpointStore's own `system_prompt` column) rather than a
    // dashboard-wide setting. nullopt/empty omits the flag, leaving
    // whatever the harness's own default is untouched — same "never
    // fabricate a value the caller didn't actually choose" discipline as
    // model/permission_mode/effort above.
    // `append_system_prompt`: appends `--append-system-prompt
    // <value>`, independent of the base override above. Legacy (Replace
    // instruction mode) calls omit it; additive launches pass context + role
    // text here while system_prompt carries the optional endpoint base.
    //
    // The command is built as a Platform::CommandSpec
    // argv (build_claude_command_spec); this string is that spec's Windows
    // rendering (render_windows_command_line), byte-identical to the
    // hand-quoted line it replaced and the same on every OS, because its
    // callers (AgentSessionRegistry start/restart via ApiRoutes and
    // ToolsOrchestrator) still take a string -- moving them onto the spec is a
    // later step (src/kaarne/Platform/COMMANDSPEC.md).
    //
    // `mcp_config_json`: the value of
    // claude_session_launch()'s ClaudeSessionLaunch::mcp_config_json. When
    // non-empty, `--mcp-config <json>` is appended LAST on the line, after
    // every other flag: the flag is VARIADIC (it swallows every following
    // non-flag token as one more config), so nothing may ever follow it.
    // Never `--strict-mcp-config` (that would drop the user's own servers).
    // nullopt/empty = the line every launch built before the --mcp-config injection, byte-for-byte.
    [[nodiscard]] std::string build_claude_command_line(
        std::optional<std::string_view> resume_session_id = std::nullopt,
        std::optional<std::string_view> model = std::nullopt,
        std::optional<std::string_view> permission_mode = std::nullopt,
        std::optional<std::string_view> effort = std::nullopt,
        bool enable_permission_prompts = false,
        std::optional<std::string_view> system_prompt = std::nullopt,
        std::optional<std::string_view> append_system_prompt = std::nullopt,
        std::optional<std::string_view> mcp_config_json = std::nullopt);

    // The same command as an argv (program "claude"). Short token values
    // (resume id, model, permission mode, effort) keep the legacy
    // WindowsQuoting::wrap_if_needed; the free-form system prompts and the
    // injected MCP config JSON use the exact `argv` quoting (Claude is spawned
    // directly by CreateProcessW, never through cmd.exe, so only `"` and `\`
    // need escaping there).
    [[nodiscard]] Platform::CommandSpec build_claude_command_spec(
        std::optional<std::string_view> resume_session_id = std::nullopt,
        std::optional<std::string_view> model = std::nullopt,
        std::optional<std::string_view> permission_mode = std::nullopt,
        std::optional<std::string_view> effort = std::nullopt,
        bool enable_permission_prompts = false,
        std::optional<std::string_view> system_prompt = std::nullopt,
        std::optional<std::string_view> append_system_prompt = std::nullopt,
        std::optional<std::string_view> mcp_config_json = std::nullopt);

    // One image a user
    // attached to a message: `data` is base64 (never raw bytes — it goes
    // straight into a JSON string), `media_type` its MIME type
    // ("image/png" etc.), mirroring the Messages API's own
    // {type:"image", source:{type:"base64", media_type, data}} block.
    //
    // `name`
    // — the original filename, if the caller had one (ApiRoutes.cpp's
    // POST .../messages route reads it from the optional `name` field on
    // each `images[]` entry; empty when the caller didn't send one, e.g.
    // every pre-existing call site/test). NEVER
    // sent to the harness — encode_stream_json_user_message below still
    // only emits `media_type`/`data` in the content block, byte-for-byte
    // unchanged, since the Messages API's own image block has no name
    // field to put it in. Exists purely for the ATTACHMENT SUMMARY
    // built on top (transcript echo, `wait`'s messages[].attachments)
    // — display metadata, never round-tripped back into the real bytes.
    //
    // The struct itself now lives in
    // UserMessage.hpp (included above), shared with the neutral envelope.

    // Best-effort decoded-byte-count for a base64 string, WITHOUT actually
    // decoding it — (len/4)*3 minus trailing '=' padding, the same
    // arithmetic any base64 decoder's own length precomputation uses.
    // Shared by ApiRoutes.cpp's transcript-echo attachment summary and
    // AgentSessionRegistry.cpp's wait attachment summary so both report the same "bytes"
    // for the same attachment — display/summary use ONLY, never used to
    // actually decode an image. Malformed/empty input yields 0, never
    // throws or asserts (this runs against caller-supplied data no
    // stricter than what encode_stream_json_user_message already accepts
    // as-is).
    [[nodiscard]] std::size_t base64_decoded_size(std::string_view base64);

    // Encodes `text` as one stdin line for a session launched via
    // build_claude_command_line's `--input-format stream-json` mode — the
    // SDKUserMessage shape Anthropic's Claude Agent SDK docs describe for
    // streaming input (`{"type":"user","message":{"role":"user","content":"..."}}`,
    // newline-terminated — stream-json is NDJSON, one full JSON value per
    // line). Callers (AgentSessionRegistry) treat a write_input failure
    // using this encoding as the same generic pipe-write failure it always
    // was; nothing here assumes the child understood the message, only
    // that the bytes reached its stdin.
    //
    // With `images`, `content` becomes the Messages API's
    // content ARRAY instead of a plain string — image blocks first, then
    // one text block (omitted when `text` is empty: an image alone is a
    // valid message). A base64 image block sent this way reaches the
    // model's vision. No images
    // keeps the original plain-string shape byte-for-byte.
    [[nodiscard]] std::string encode_stream_json_user_message(
        std::string_view text, const std::vector<UserImageAttachment>& images = {});

    // The stream-json control_request shape for interrupting the CURRENT
    // turn without ending the process, per the Claude Agent SDK's own
    // bidirectional control-message protocol. Distinct from
    // encode_stream_json_user_message above: that's a turn (an
    // SDKUserMessage), this is a control-plane message the harness answers
    // out of band with a control_response, matched by `request_id` — the
    // caller's own correlation token (ProcessSupervisor.cpp generates one
    // per call), echoed back verbatim so the caller can match ITS own
    // response specifically, not just "a" response, since more than one
    // control_request could plausibly be in flight at once (e.g. two
    // near-simultaneous interrupt calls on the same session). A control_response
    // with subtype "success" comes
    // back, the running tool call stops, "[Request interrupted by user for
    // tool use]" is injected into the transcript, and a result event is
    // emitted for the interrupted turn — the process itself stays alive.
    [[nodiscard]] std::string encode_control_request_interrupt(std::string_view request_id);

    // One parsed stream-json control_response line. Replaces the old
    // substring scan (a "control_response" substring plus the WORD "success"
    // anywhere on the line), under which an error response quoting
    // "success" in its message, or assistant text mentioning both words,
    // could read as an acknowledgement.
    struct ClaudeControlResponse
    {
        std::string request_id;
        std::string subtype;
        [[nodiscard]] bool success() const { return subtype == "success"; }
    };

    // The longest single control line an adapter buffers while waiting for
    // its newline; a longer line is discarded through its newline (it can
    // never be a control_response this process asked for).
    inline constexpr std::size_t kClaudeMaxControlLineBytes = 1024 * 1024;

    // `line` is ONE complete line without its trailing newline. Returns a
    // value only for a real JSON object {"type":"control_response",
    // "response":{"request_id":<string>,"subtype":<string>,...}}; anything
    // else (non-JSON, another type, a non-string request_id/subtype, a
    // missing response object) is std::nullopt. Correlation against the
    // OUTSTANDING request ids is the caller's job (the session adapter).
    [[nodiscard]] std::optional<ClaudeControlResponse> parse_claude_control_response(std::string_view line);

    // ---------------------------------------------------------------------
    // A Claude
    // session launched in a directory where Claude itself would find NO
    // Kaarne MCP server (no .mcp.json declaring its active key -- the old key does not count -- at the
    // directory or any ancestor) gets the Kaarne entry on its own launch line
    // as `--mcp-config <inline json>`, for that session only, and says so
    // loudly (launch warning, transcript note, server.log, session JSON).
    // Worktrees, quick-chat dirs and the primary checkout carry the file and
    // keep the line they always had, byte-for-byte.
    //
    // Every Claude SESSION spawn (dashboard launch, MCP launch tool, manual
    // resume, interrupt-respawn) calls claude_session_launch() and passes its
    // mcp_config_json to build_claude_command_line (source-scanned by
    // tests/claude_launch_overrides_test.cpp).
    // ---------------------------------------------------------------------

    // The injected entry's values. Never a credential: Claude hands its own
    // process env (KAARNE_AGENT_SESSION_ID, KAARNE_DAEMON_URL/TOKEN, ...) to
    // every stdio MCP server it starts, so identity and the
    // daemon token reach the nested Kaarne without ever being on the line.
    struct ClaudeMcpLaunchConfig
    {
        std::string command;      // the Kaarne executable the nested MCP server runs
        std::string project_root; // env.KAARNE_PROJECT_ROOT (the session's working dir)
        std::string repo_root;    // env.KAARNE_REPO_ROOT; omitted when empty (file-route rule)
    };

    // The longest injected JSON accepted; a longer one is refused, never cut
    // (CreateProcessW's whole line is limited to 32767 characters).
    inline constexpr std::size_t kClaudeMcpConfigJsonMax = 32000;

    // `{"mcpServers":{"<key>":{"args":[],"command":...,"env":{...},"type":"stdio"}}}`
    // -- the same entry write_mcp_json_stdio writes for the file route
    // (KaarneInitMcpJson.cpp), compact, keys sorted. Error = an empty
    // command/project root, a value that is not valid UTF-8, or a JSON over
    // kClaudeMcpConfigJsonMax.
    [[nodiscard]] std::expected<std::string, std::string> claude_mcp_config_json(const ClaudeMcpLaunchConfig& config);

    // THE detection: Claude's own project-.mcp.json discovery. Walks from
    // `dir` (made absolute) to the filesystem root, at most 32 levels, and
    // -- unlike the Codex walker -- does NOT stop at a `.git` entry (Claude
    // does not either). Found <=> a `.mcp.json` whose
    // mcpServers.<active key> is a JSON object; `path` names that file. An
    // unreadable/invalid file, or one without that entry, does not count
    // and the walk continues upward (Claude merges servers across levels).
    // Deliberately NOT consulted: ~/.claude.json (user/local-scope servers
    // -- a credentials-bearing file; parity with the Codex launch ignoring
    // ~/.codex/config.toml), and a settings file's
    // enabledMcpjsonServers/disabledMcpjsonServers (ignored;
    // an injected --mcp-config entry is not subject to project-server approval).
    struct ClaudeKaarneMcpConfig
    {
        bool found = false;
        std::filesystem::path path;
    };
    [[nodiscard]] ClaudeKaarneMcpConfig find_claude_kaarne_mcp_config(const std::filesystem::path& dir);

    // Inject when no Kaarne configuration is found from `working_dir` upward.
    // `existing_config` names the file that made it unnecessary.
    struct ClaudeLaunchOverridesDecision
    {
        bool inject = false;
        std::filesystem::path existing_config;
    };
    [[nodiscard]] ClaudeLaunchOverridesDecision decide_claude_launch_overrides(const std::filesystem::path& working_dir);

    // The Claude twin of apply_codex_launch_overrides_
    // instructions. An injected Claude session reads no CLAUDE.md of Kaarne's,
    // so the Kaarne instruction section (claude_foreign_section_text(): a short
    // Claude preface + the client-neutral AGENTS.md section) rides the
    // --append-system-prompt value, for that session only and never persisted.
    //   Append mode : role/context first, the section last (a blank line), ONE flag.
    //   Replace mode: the role stays on --system-prompt, the section is its
    //                 own --append-system-prompt (both are seen).
    // Skipped when the session's endpoint sets its own base system prompt (a
    // small local model fed more text than it asked for); dropped -- only the
    // section, never cut text, never a refusal -- when the whole rendered
    // command line would exceed kClaudeCommandLineSectionCap characters.
    enum class ClaudeForeignSectionState
    {
        NotApplicable,         // not injected (a configured directory), or nothing decided
        Applied,               // the section is on the line
        SkippedEndpointPrompt, // the endpoint's own base system prompt is non-empty
        DroppedLineCap,        // the line would have exceeded the cap with the section
    };
    inline constexpr std::size_t kClaudeCommandLineSectionCap = 30000;

    // The loud text (launch warning, transcript note, server.log line). `state`
    // (default Applied) selects the one sentence about the instruction section.
    [[nodiscard]] std::string claude_launch_overrides_notice(
        const std::filesystem::path& working_dir, ClaudeForeignSectionState state = ClaudeForeignSectionState::Applied);

    // The Claude command-line
    // guard. A Claude session is ONE direct CreateProcessW line (hard limit
    // 32767 UTF-16 characters, NUL included); the role/system prompt, the launch
    // context, the --mcp-config JSON and the foreign-dir instruction section
    // all ride on it. Above kClaudeCommandLineMax (headroom under the hard limit;
    // the section drop at kClaudeCommandLineSectionCap sits below it)
    // the launch is REFUSED before the spawn -- never truncated -- with one
    // message: the total, the limit and the largest contributor by name.
    inline constexpr std::size_t kClaudeCommandLineMax = 32000;

    // One named share of the rendered line, in CreateProcessW characters
    // (the argv-quoted value as it appears on the line).
    struct ClaudeLineContributor
    {
        std::string name;
        std::size_t chars = 0;
    };

    // The line's length as CreateProcessW counts it: UTF-16 code units of the
    // UTF-8 text the supervisor widens (a 4-byte sequence is 2 units).
    [[nodiscard]] std::size_t windows_command_line_chars(std::string_view utf8_line);

    // The pure decision. nullopt = within `limit`. Otherwise the whole refusal
    // text: total characters, the limit, the largest contributor by name with
    // its size, the other contributors, and -- when `section` is DroppedLineCap
    // -- that the instruction section was already dropped and it still does not
    // fit. Ends with "Nothing was launched."
    [[nodiscard]] std::optional<std::string> check_claude_command_line(std::string_view line,
        const std::vector<ClaudeLineContributor>& contributors,
        ClaudeForeignSectionState section = ClaudeForeignSectionState::NotApplicable, std::size_t limit = kClaudeCommandLineMax);

    // What a Claude session spawn site needs. `mcp_config_json` goes straight
    // into build_claude_command_line's last parameter (nullopt = the line is
    // unchanged); `directory_line` is the notice, present only when injected.
    // `skipped_no_working_dir`: the row has no working directory (an old row),
    // so nothing could be decided -- no injection, a server.log line only,
    // never a refusal.
    struct ClaudeSessionLaunch
    {
        // Set by build_claude_line_with_foreign_section when the
        // rendered line is over kClaudeCommandLineMax; the site refuses the
        // spawn with this text (and must not spawn).
        std::optional<std::string> line_refusal;
        std::optional<std::string> mcp_config_json;
        bool overrides_injected = false;
        std::optional<std::string> directory_line;
        bool skipped_no_working_dir = false;
        // What happened to the instruction section; set by
        // build_claude_line_with_foreign_section (NotApplicable until then).
        ClaudeForeignSectionState foreign_section = ClaudeForeignSectionState::NotApplicable;
        // The distinct launch warning for SkippedEndpointPrompt / DroppedLineCap.
        std::optional<std::string> foreign_section_warning;
    };

    // The ONE function every Claude session spawn calls. Builds the config
    // from this process (its own executable, own_repo_root_env) when the
    // decision says inject. Error = the launch must be refused with that reason.
    [[nodiscard]] std::expected<ClaudeSessionLaunch, std::string> claude_session_launch(const std::filesystem::path& working_dir);

    // Same, with an explicit config (hermetic tests; the overload above calls
    // it with the process-derived one).
    [[nodiscard]] std::expected<ClaudeSessionLaunch, std::string> claude_session_launch(
        const std::filesystem::path& working_dir, const ClaudeMcpLaunchConfig& config);

    // A transcript line (Kaarne-native kaarne_context_note, phase
    // "claude_launch_overrides"), the server.log line for `context` (e.g.
    // "POST /api/agent-sessions session=<id>"), and the server.log line for a
    // skipped decision (no working directory).
    [[nodiscard]] std::string claude_launch_overrides_transcript_line(
        const std::filesystem::path& working_dir, ClaudeForeignSectionState state = ClaudeForeignSectionState::Applied);
    [[nodiscard]] std::string claude_launch_overrides_log_line(std::string_view context, const std::filesystem::path& working_dir,
        ClaudeForeignSectionState state = ClaudeForeignSectionState::Applied);
    [[nodiscard]] std::string claude_launch_overrides_skipped_log_line(std::string_view context);

    // Builds the real command line for one Claude session spawn.
    // `build` renders the line from the instructions it is handed (the site's
    // own build_claude_command_line call). When `launch` is injected this
    // applies the section to a COPY of `instructions` (see the enum above),
    // renders, drops only the section when the line exceeds the cap, records
    // the outcome and the matching notice/warning on `launch`, and returns the
    // line. A launch that is not injected renders `instructions` unchanged.
    // `endpoint_prompt` is the bound endpoint's own system prompt (empty = none).
    //
    // The SAME call then measures the final line (the one the
    // supervisor would spawn) against kClaudeCommandLineMax and sets
    // launch.line_refusal when it is over -- every spawn site checks it before
    // spawning. `parts` are the role and launch-context texts the instructions
    // were resolved from (only to name the largest contributor; the line comes
    // from `build`); left empty, the instruction text is named as one share.
    using ClaudeLineBuilder = std::function<std::string(const ResolvedLaunchInstructions&)>;
    struct ClaudeLaunchTextParts
    {
        std::string_view role;
        std::string_view launch_context;
    };
    [[nodiscard]] std::string build_claude_line_with_foreign_section(ClaudeSessionLaunch& launch,
        const std::filesystem::path& working_dir, const ResolvedLaunchInstructions& instructions, std::string_view endpoint_prompt,
        const ClaudeLineBuilder& build, const ClaudeLaunchTextParts& parts = {});

    // The server.log line for a refused line (`context` as for the other log
    // lines, e.g. "POST /api/agent-sessions"), and the transcript note
    // (kaarne_context_note, phase "claude_command_line_refused") for a session
    // that already exists (resume, respawn).
    [[nodiscard]] std::string claude_line_refusal_log_line(std::string_view context, std::string_view refusal);
    [[nodiscard]] std::string claude_line_refusal_transcript_line(std::string_view refusal);

    // The server.log line for a skipped/dropped section (empty when the launch
    // has no such warning).
    [[nodiscard]] std::string claude_foreign_section_log_line(std::string_view context, const ClaudeSessionLaunch& launch);
} // namespace kaarne::Orchestrator
