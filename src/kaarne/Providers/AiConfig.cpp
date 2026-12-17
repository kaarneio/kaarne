// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Providers/AiConfig.hpp"

#include "kaarne/Env.hpp"

#include <charconv>
#include <iostream>

namespace kaarne::Providers
{
    namespace
    {
        // "http"/"openai" both mean the OpenAI-compatible /v1/embeddings
        // shape — "openai" accepted as an alias since that's the API this
        // backend actually speaks, even though HttpProvider itself stays
        // named generically (never couple to one
        // runtime's name). Returns nullopt for anything unrecognized.
        [[nodiscard]] std::optional<Backend> parse_backend(std::string_view value)
        {
            if (value.empty() || value == "http" || value == "openai")
            {
                return Backend::Http;
            }
            if (value == "ollama")
            {
                return Backend::Ollama;
            }
            return std::nullopt;
        }
    } // namespace

    std::optional<EmbeddingConfig> resolve_embedding_config_from_env()
    {
        auto base_url = brand_env("EMBEDDING_BASE_URL");
        auto model = brand_env("EMBEDDING_MODEL");
        auto dimensions_str = brand_env("EMBEDDING_DIMENSIONS");
        if (!base_url || !model || !dimensions_str)
        {
            return std::nullopt;
        }

        std::size_t dimensions = 0;
        const auto parse_result =
            std::from_chars(dimensions_str->data(), dimensions_str->data() + dimensions_str->size(), dimensions);
        if (parse_result.ec != std::errc{} || dimensions == 0)
        {
            std::cerr << "Kaarne: KAARNE_EMBEDDING_DIMENSIONS is not a valid positive integer; starting with no embedding provider"
                       << std::endl;
            return std::nullopt;
        }

        const auto provider_str = brand_env("EMBEDDING_PROVIDER");
        const auto backend = parse_backend(provider_str.value_or(""));
        if (!backend)
        {
            std::cerr << "Kaarne: KAARNE_EMBEDDING_PROVIDER=\"" << *provider_str
                       << "\" is not recognized (expected \"http\", \"openai\", or \"ollama\"); starting with no embedding provider"
                       << std::endl;
            return std::nullopt;
        }

        const auto allow_remote_str = brand_env("EMBEDDING_ALLOW_REMOTE");
        const bool allow_remote = allow_remote_str.has_value() && *allow_remote_str == "1";

        const auto token = brand_env("EMBEDDING_TOKEN");

        return EmbeddingConfig{
            .endpoint =
                EndpointConfig{
                    .backend = *backend,
                    .base_url = *base_url,
                    .model = *model,
                    .token = token.value_or(""),
                    .allow_remote = allow_remote,
                },
            .dimensions = dimensions,
        };
    }

    std::optional<EndpointConfig> resolve_generation_config_from_env()
    {
        auto base_url = brand_env("GENERATION_BASE_URL");
        auto model = brand_env("GENERATION_MODEL");
        if (!base_url || !model)
        {
            return std::nullopt;
        }

        // See this function's own header comment: generation's default
        // backend is Ollama, not Http — parse_backend's own default stays
        // Http (embeddings' rule), so an empty _PROVIDER is substituted
        // here before falling through to the shared parser; an explicit,
        // unrecognized value still reaches parse_backend and gets its own
        // "not recognized" diagnostic below. "http"/"openai" select the
        // OpenAI-compatible /v1/chat/completions backend
        // (Providers::create_generation_provider).
        const auto provider_str = brand_env("GENERATION_PROVIDER");
        const auto backend =
            provider_str && !provider_str->empty() ? parse_backend(*provider_str) : std::make_optional(Backend::Ollama);
        if (!backend)
        {
            std::cerr << "Kaarne: KAARNE_GENERATION_PROVIDER=\"" << *provider_str
                       << "\" is not recognized (expected \"ollama\", \"http\", or \"openai\"); "
                          "starting with no generation capability"
                       << std::endl;
            return std::nullopt;
        }

        const auto allow_remote_str = brand_env("GENERATION_ALLOW_REMOTE");
        const bool allow_remote = allow_remote_str.has_value() && *allow_remote_str == "1";
        const auto token = brand_env("GENERATION_TOKEN");

        return EndpointConfig{
            .backend = *backend,
            .base_url = *base_url,
            .model = *model,
            .token = token.value_or(""),
            .allow_remote = allow_remote,
        };
    }

    std::optional<std::int64_t> resolve_generation_max_input_tokens_from_env()
    {
        const auto value = brand_env("GENERATION_MAX_INPUT_TOKENS");
        if (!value || value->empty())
        {
            return std::nullopt;
        }
        std::int64_t tokens = 0;
        const auto parse_result = std::from_chars(value->data(), value->data() + value->size(), tokens);
        if (parse_result.ec != std::errc{} || parse_result.ptr != value->data() + value->size() || tokens <= 0)
        {
            std::cerr << "Kaarne: KAARNE_GENERATION_MAX_INPUT_TOKENS is not a valid positive integer; generation input will not be trimmed"
                       << std::endl;
            return std::nullopt;
        }
        return tokens;
    }
} // namespace kaarne::Providers
