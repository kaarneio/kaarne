// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The context-window
// calculator: how much a session has ALREADY been handed before its first
// user word, part by part, as an estimate in tokens.
//
// Pure and I/O-free: every input is a string the caller already read (the
// route reads the endpoint row, the profile, the guidance files and the
// served tools/list; this module reads nothing, probes nothing, spawns
// nothing). That keeps it hermetic and lets a preflight reuse it with
// a real tokenizer without this file knowing a server exists.
//
// The estimator is a bytes-per-token ratio (stated, see
// kDefaultBytesPerToken). A caller that CAN count exactly -- a preflight wiring a
// llama-server /tokenize call (LlamaServerClient, not merged
// when this was written) -- injects a TokenCounter; a part it answers is
// marked method="counter", any part it declines (nullopt) falls back to the
// ratio per part, so a flaky endpoint never zeroes a part.

#include "kaarne/Orchestrator/LaunchInstructions.hpp"
#include "kaarne/Orchestrator/PromptMacros.hpp"

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    // Bytes per token used when no exact counter answers. 3.5 is deliberately
    // on the conservative (token-rich) side of the 3.6-4.0 that the
    // figures here imply (36 KB of Kaarne tool JSON ~ 9-10k tokens;
    // CLAUDE.md+AGENTS.md ~ 4.2k tokens): a preflight that over-counts by
    // ~10% refuses early, one that under-counts lets a truncated session
    // through. English prose is ~4, JSON schemas and code a little denser.
    inline constexpr double kDefaultBytesPerToken = 3.5;

    // Exact token count for `text`, or nullopt = "cannot count this one".
    using TokenCounter = std::function<std::optional<std::size_t>(std::string_view)>;

    struct TokenEstimator
    {
        double bytes_per_token = kDefaultBytesPerToken;
        TokenCounter counter; // optional; empty = ratio only

        struct Estimate
        {
            std::size_t tokens = 0;
            bool counted = false; // true = from `counter`, false = from the ratio
        };
        [[nodiscard]] Estimate estimate(std::string_view text) const;
    };

    // What the harness itself contributes (its own system prompt and built-in
    // tools) -- not something Kaarne can read, so it is a per-harness constant,
    // stated as an assumption with its source.
    struct HarnessConstant
    {
        std::string harness;
        std::size_t tokens = 0;
        std::string source; // the assumption's provenance, always non-empty
    };
    [[nodiscard]] HarnessConstant harness_context_constant(std::string_view harness_key);

    struct GuidanceFile
    {
        std::string name;    // "CLAUDE.md" / "AGENTS.md"
        std::string content; // the file's bytes ("" when the file does not exist)
        bool exists = false;
    };

    struct LaunchPayloadInput
    {
        InstructionMode mode = InstructionMode::Replace;
        std::string endpoint_system_prompt;
        std::string role_text; // the profile's system_prompt_append
        std::string launch_context;
        // The tools/list result exactly as served (`{"tools":[...]}`), or
        // empty when the caller has none. Kaarne serves the SAME list to every
        // profile (Server::handle_tools_list takes no profile), so this is
        // what the session sees whatever allowed_tools says.
        std::string tools_list_json;
        // The profile's allowed_tools_json names; nullopt = unrestricted.
        std::optional<std::vector<std::string>> allowed_tools;
        std::vector<GuidanceFile> guidance_files;
        std::string harness_key; // "claude_code" | "codex" | other
    };

    struct PayloadPart
    {
        std::string id;     // instructions_base | instructions_developer | kaarne_tools | guidance:<file> | harness_constant
        std::string label;
        std::size_t bytes = 0;
        std::size_t tokens = 0;
        std::string method; // "counter" | "ratio" | "assumption"
        std::string note;
        // guidance parts only: bytes of the <kaarne>...</kaarne> managed block
        // inside the file (0 = no block). Informational, already in `bytes`.
        std::size_t managed_block_bytes = 0;
    };

    struct LaunchPayload
    {
        std::vector<PayloadPart> parts;
        std::size_t total_bytes = 0;
        std::size_t total_tokens = 0;
        double bytes_per_token = kDefaultBytesPerToken;

        // Pieces the instructions are built from (before resolve_launch_
        // instructions joins them), so a reader sees role text apart from the
        // endpoint prompt.
        std::size_t endpoint_system_prompt_bytes = 0;
        std::size_t role_text_bytes = 0;
        std::size_t launch_context_bytes = 0;

        // Tools: the allow-list question. The part above
        // counts the FULL list because that is what is served. The two
        // "if_filtered" figures say what it WOULD be were the list cut to the
        // allow-list -- the saving a future filtered tools/list could deliver.
        // false always today; the field exists so a change flips a visible
        // fact instead of a stale comment.
        bool tools_list_shrunk_by_allow_list = false;
        std::size_t tools_total_count = 0;
        std::optional<std::size_t> tools_allowed_count; // nullopt = unrestricted
        std::size_t tools_bytes_if_filtered = 0;
        std::size_t tools_tokens_if_filtered = 0;
    };

    // Bytes of the first "<kaarne>" ... "</kaarne>" span (markers included), 0 when absent or unterminated.
    [[nodiscard]] std::size_t managed_block_bytes(std::string_view content);

    [[nodiscard]] LaunchPayload compute_launch_payload(const LaunchPayloadInput& input, const TokenEstimator& estimator = {});

    // The payload as a JSON object string (route body).
    [[nodiscard]] std::string launch_payload_json(const LaunchPayload& payload);

    // One Kaarne-delivered text part of a launch, raw -> expanded: the byte
    // counts the editor's "Preview resolved" card shows beside each part, and the macros it used / could not resolve.
    // Pure: the caller hands in the raw text and the value map; the engine does the rest.
    struct MacroPartReport
    {
        std::string part;    // endpoint | launchContext | role | brief | prompt
        std::string channel; // system | prompt
        std::size_t raw_bytes = 0;
        std::size_t expanded_bytes = 0; // == raw_bytes when the part has no macro; meaningless when !expanded_ok
        bool expanded_ok = true;        // false: the launch would refuse this part (`error` says why)
        std::vector<std::string> used;        // known names, first-use order
        std::vector<std::string> unavailable; // plain form with no value: the refusal
        std::vector<std::string> fell_back;   // `{{x?}}` / `{{x|d}}` that had no value and rendered their fallback
        std::vector<std::string> unknown;
        std::vector<std::string> malformed;
        std::vector<std::string> misplaced;
        std::string error;
    };

    [[nodiscard]] MacroPartReport report_macro_part(
        std::string_view part, PromptMacros::Channel channel, std::string_view raw, const PromptMacros::MacroContext& ctx);

    // The reports as a JSON array string (camelCase keys, `expandedBytes` null when the part would be refused).
    [[nodiscard]] std::string macro_parts_json(const std::vector<MacroPartReport>& reports);
} // namespace kaarne::Orchestrator
