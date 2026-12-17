// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Providers/AiConfig.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Providers
{
    // The one text-generation
    // seam every auxiliary consumer (memory distill, orchestrator summary,
    // later wiki generation / commit messages) goes through. Two
    // implementations sit behind it, chosen by one factory from
    // an EndpointConfig:
    //
    //   Backend::Ollama -> Ollama native POST /api/generate, with
    //                      options.num_ctx sized from the prompt (never
    //                      clamped — this seam targets >=150K-token local
    //                      contexts, so a 200000 request passes through).
    //   Backend::Http   -> OpenAI-compatible POST /v1/chat/completions,
    //                      non-streaming, system + user messages, bearer
    //                      token when set. Covers llama-server and Ollama's
    //                      own compatibility route.
    //
    // httplib.h is included in GenerationProvider.cpp only (same policy as
    // OllamaClient / HttpProvider).

    // Per-call limits. Every field is "no limit unless set".
    struct GenerationLimits
    {
        // Upper bound on the estimated input (system + prompt) in tokens.
        // Unset = nothing is ever trimmed (the server's own context rules
        // then apply).
        std::optional<std::int64_t> max_input_tokens;
        // The first `keep_head_chars` bytes of the prompt are never trimmed:
        // callers put their task instruction there, and the content to
        // condense after it. Trimming removes the OLDEST content, i.e. the
        // bytes immediately after this head.
        std::size_t keep_head_chars = 0;
    };

    struct GenerationResult
    {
        bool ok = false;
        std::string text;  // the model's reply; empty unless ok
        std::string error; // human-readable; empty when ok
        int http_status = 0; // HTTP status of a non-200 reply, else 0
        bool trimmed = false;           // input exceeded the budget and was cut
        std::size_t trimmed_chars = 0;  // characters (Unicode code points) removed from the prompt
        std::int64_t estimated_input_tokens = 0; // of what was actually sent
        std::optional<std::int64_t> num_ctx;     // Ollama only: the options.num_ctx that was sent
    };

    class GenerationProvider
    {
    public:
        virtual ~GenerationProvider() = default;

        // Blocking, no streaming; does the HTTP round-trip itself, so a caller
        // holding a lock must release it around this call.
        [[nodiscard]] virtual GenerationResult generate(
            std::string_view system, std::string_view prompt, const GenerationLimits& limits = {}) const = 0;

        // "ollama" or "openai-chat" — for messages and tests.
        [[nodiscard]] virtual std::string_view kind() const = 0;
    };

    // Bytes-per-token heuristic used for every estimate here. Deliberately
    // stated, not measured: ceil(bytes / 4) is the usual English/code rule of
    // thumb. A tokenizer-accurate count (llama-server /tokenize) is not used here.
    inline constexpr std::int64_t kEstimatedBytesPerToken = 4;

    [[nodiscard]] std::int64_t estimate_tokens(std::size_t bytes);

    // Ollama num_ctx for a request whose input is estimated at
    // `estimated_input_tokens`: input + kOllamaOutputHeadroomTokens, rounded
    // up to a multiple of kOllamaNumCtxStep (so nearby prompt sizes share one
    // value and Ollama does not reload the model for every call), floor
    // kOllamaMinNumCtx. There is NO upper clamp.
    inline constexpr std::int64_t kOllamaOutputHeadroomTokens = 2048;
    inline constexpr std::int64_t kOllamaNumCtxStep = 2048;
    inline constexpr std::int64_t kOllamaMinNumCtx = 4096;
    [[nodiscard]] std::int64_t ollama_num_ctx_for(std::int64_t estimated_input_tokens);

    struct TrimmedPrompt
    {
        std::string text;               // head + (marker + tail when trimmed)
        bool trimmed = false;
        std::size_t trimmed_chars = 0;  // code points removed
    };

    // Applies limits.max_input_tokens to system + prompt. Unset, or already
    // within budget: the prompt comes back byte-identical. Otherwise the
    // oldest content (right after limits.keep_head_chars) is cut at a UTF-8
    // boundary and replaced by a visible "[trimmed N chars]\n" marker, so
    // neither the server nor this code truncates silently. unexpected when
    // the system prompt plus the head plus the marker alone exceed the
    // budget (nothing sensible is left to send).
    [[nodiscard]] std::expected<TrimmedPrompt, Error> trim_prompt_to_budget(
        std::string_view system, std::string_view prompt, const GenerationLimits& limits);

    // The one factory. Backend::Ollama -> native /api/generate,
    // Backend::Http -> /v1/chat/completions. Refuses a non-loopback base_url
    // unless config.allow_remote, like the other providers. `config.model` is
    // what gets sent; callers wanting a per-call model override pass a copy.
    [[nodiscard]] std::expected<std::unique_ptr<GenerationProvider>, Error> create_generation_provider(const EndpointConfig& config);
} // namespace kaarne::Providers
