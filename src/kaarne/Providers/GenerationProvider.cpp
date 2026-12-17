// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Providers/GenerationProvider.hpp"

#include "kaarne/Net.hpp"
#include "kaarne/Providers/OllamaClient.hpp"

// Same MSVC /W4 accommodation as OllamaClient.cpp / HttpProvider.cpp.
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <utility>

namespace kaarne::Providers
{
    std::int64_t estimate_tokens(std::size_t bytes)
    {
        const auto b = static_cast<std::int64_t>(bytes);
        return (b + kEstimatedBytesPerToken - 1) / kEstimatedBytesPerToken;
    }

    std::int64_t ollama_num_ctx_for(std::int64_t estimated_input_tokens)
    {
        std::int64_t needed = estimated_input_tokens + kOllamaOutputHeadroomTokens;
        needed = ((needed + kOllamaNumCtxStep - 1) / kOllamaNumCtxStep) * kOllamaNumCtxStep;
        return needed < kOllamaMinNumCtx ? kOllamaMinNumCtx : needed;
    }

    namespace
    {
        // Longest marker this file writes: "[trimmed " + up to 20 digits +
        // " chars]\n". Reserved up front so the digit count of N cannot push
        // the result over budget.
        constexpr std::size_t kMarkerReserveBytes = 40;

        [[nodiscard]] bool is_utf8_continuation(char c)
        {
            return (static_cast<unsigned char>(c) & 0xC0U) == 0x80U;
        }

        [[nodiscard]] std::size_t count_code_points(std::string_view text)
        {
            std::size_t count = 0;
            for (const char c : text)
            {
                if (!is_utf8_continuation(c))
                {
                    ++count;
                }
            }
            return count;
        }

        // The loopback gate every provider in this module family enforces.
        [[nodiscard]] std::optional<Error> check_base_url(const EndpointConfig& config)
        {
            const std::string host = extract_host_from_base_url(config.base_url);
            if (!config.allow_remote && !is_loopback_address(host))
            {
                return Error{
                    .code = 0,
                    .message = "refusing a non-loopback generation base_url (" + config.base_url +
                        ") unless allow_remote is explicitly set — Kaarne does not silently send "
                        "source code to a third party"};
            }
            return std::nullopt;
        }

        // Shared front half of both backends: trim, or hand back a failed
        // result carrying the reason.
        [[nodiscard]] std::expected<TrimmedPrompt, GenerationResult> prepare_prompt(
            std::string_view system, std::string_view prompt, const GenerationLimits& limits)
        {
            auto trimmed = trim_prompt_to_budget(system, prompt, limits);
            if (!trimmed)
            {
                GenerationResult failed;
                failed.error = trimmed.error().message;
                return std::unexpected(std::move(failed));
            }
            return std::move(*trimmed);
        }

        void fill_input_info(GenerationResult& result, std::string_view system, const TrimmedPrompt& prompt)
        {
            result.trimmed = prompt.trimmed;
            result.trimmed_chars = prompt.trimmed_chars;
            result.estimated_input_tokens = estimate_tokens(system.size() + prompt.text.size());
        }

        class OllamaGenerationProvider final : public GenerationProvider
        {
        public:
            OllamaGenerationProvider(OllamaClient client, std::string model) : client_{std::move(client)}, model_{std::move(model)} {}

            [[nodiscard]] GenerationResult generate(
                std::string_view system, std::string_view prompt, const GenerationLimits& limits) const override
            {
                auto prepared = prepare_prompt(system, prompt, limits);
                if (!prepared)
                {
                    return std::move(prepared.error());
                }
                GenerationResult result;
                fill_input_info(result, system, *prepared);
                result.num_ctx = ollama_num_ctx_for(result.estimated_input_tokens);

                auto generated = client_.generate(model_, prepared->text, system, GenerateOptions{.num_ctx = result.num_ctx});
                if (!generated)
                {
                    result.error = generated.error().message;
                    result.http_status = generated.error().code;
                    return result;
                }
                result.ok = true;
                result.text = std::move(*generated);
                return result;
            }

            [[nodiscard]] std::string_view kind() const override { return "ollama"; }

        private:
            OllamaClient client_;
            std::string model_;
        };

        class OpenAiChatGenerationProvider final : public GenerationProvider
        {
        public:
            explicit OpenAiChatGenerationProvider(EndpointConfig config) : config_{std::move(config)} {}

            [[nodiscard]] GenerationResult generate(
                std::string_view system, std::string_view prompt, const GenerationLimits& limits) const override
            {
                auto prepared = prepare_prompt(system, prompt, limits);
                if (!prepared)
                {
                    return std::move(prepared.error());
                }
                GenerationResult result;
                fill_input_info(result, system, *prepared);

                nlohmann::json messages = nlohmann::json::array();
                if (!system.empty())
                {
                    messages.push_back({{"role", "system"}, {"content", std::string{system}}});
                }
                messages.push_back({{"role", "user"}, {"content", prepared->text}});
                const nlohmann::json request_body{
                    {"model", config_.model},
                    {"messages", messages},
                    {"stream", false},
                };

                httplib::Client client{config_.base_url};
                client.set_connection_timeout(10, 0);
                // A long local prefill (100K+ tokens) takes minutes on modest
                // hardware; Ollama's native path keeps its own 180s.
                client.set_read_timeout(600, 0);
                if (!config_.token.empty())
                {
                    client.set_bearer_token_auth(config_.token);
                }

                httplib::Result http;
                try
                {
                    http = client.Post("/v1/chat/completions", request_body.dump(), "application/json");
                }
                catch (const std::exception& e)
                {
                    result.error = std::string{"openai-chat /v1/chat/completions request threw: "} + e.what();
                    return result;
                }
                if (!http)
                {
                    result.error = "openai-chat /v1/chat/completions request failed: " + httplib::to_string(http.error());
                    return result;
                }
                if (http->status != 200)
                {
                    result.http_status = http->status;
                    result.error = "openai-chat /v1/chat/completions returned HTTP " + std::to_string(http->status) + ": " + http->body;
                    return result;
                }

                nlohmann::json parsed;
                try
                {
                    parsed = nlohmann::json::parse(http->body);
                }
                catch (const nlohmann::json::exception& e)
                {
                    result.error = std::string{"openai-chat /v1/chat/completions response was not valid JSON: "} + e.what();
                    return result;
                }

                if (!parsed.is_object() || !parsed.contains("choices") || !parsed["choices"].is_array() || parsed["choices"].empty() ||
                    !parsed["choices"][0].is_object())
                {
                    result.error = "openai-chat /v1/chat/completions response missing a `choices` array with a first choice";
                    return result;
                }
                const auto& first = parsed["choices"][0];
                if (!first.contains("message") || !first["message"].is_object() || !first["message"].contains("content") ||
                    !first["message"]["content"].is_string())
                {
                    result.error = "openai-chat /v1/chat/completions response missing `choices[0].message.content` string";
                    return result;
                }
                result.ok = true;
                result.text = first["message"]["content"].get<std::string>();
                return result;
            }

            [[nodiscard]] std::string_view kind() const override { return "openai-chat"; }

        private:
            EndpointConfig config_;
        };
    } // namespace

    std::expected<TrimmedPrompt, Error> trim_prompt_to_budget(
        std::string_view system, std::string_view prompt, const GenerationLimits& limits)
    {
        TrimmedPrompt out;
        out.text = std::string{prompt};
        if (!limits.max_input_tokens || *limits.max_input_tokens <= 0)
        {
            return out;
        }
        const auto budget_bytes = static_cast<std::size_t>(*limits.max_input_tokens) * static_cast<std::size_t>(kEstimatedBytesPerToken);
        if (system.size() + prompt.size() <= budget_bytes)
        {
            return out;
        }

        const std::size_t head = std::min(limits.keep_head_chars, prompt.size());
        if (system.size() + head + kMarkerReserveBytes >= budget_bytes)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "generation input budget of " + std::to_string(*limits.max_input_tokens) +
                    " tokens cannot fit the system prompt and instruction alone"});
        }
        const std::size_t keep_tail = budget_bytes - system.size() - head - kMarkerReserveBytes;
        std::size_t cut_end = prompt.size() - keep_tail; // the tail starts here; [head, cut_end) is dropped
        while (cut_end < prompt.size() && is_utf8_continuation(prompt[cut_end]))
        {
            ++cut_end; // never split a UTF-8 sequence
        }

        out.trimmed = true;
        out.trimmed_chars = count_code_points(prompt.substr(head, cut_end - head));
        out.text = std::string{prompt.substr(0, head)};
        out.text += "[trimmed " + std::to_string(out.trimmed_chars) + " chars]\n";
        out.text += std::string{prompt.substr(cut_end)};
        return out;
    }

    std::expected<std::unique_ptr<GenerationProvider>, Error> create_generation_provider(const EndpointConfig& config)
    {
        if (config.model.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "generation provider requires a model name"});
        }
        if (auto refused = check_base_url(config))
        {
            return std::unexpected(std::move(*refused));
        }
        switch (config.backend)
        {
            case Backend::Ollama:
            {
                auto client = OllamaClient::create(OllamaClient::Config{
                    .base_url = config.base_url, .token = config.token, .allow_remote = config.allow_remote});
                if (!client)
                {
                    return std::unexpected(client.error());
                }
                return std::make_unique<OllamaGenerationProvider>(std::move(*client), config.model);
            }
            case Backend::Http:
                return std::make_unique<OpenAiChatGenerationProvider>(config);
        }
        return std::unexpected(Error{.code = 0, .message = "unknown generation backend"});
    }
} // namespace kaarne::Providers
