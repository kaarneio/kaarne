// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Embedding/OllamaProvider.hpp"

#include <utility>

namespace kaarne::Embedding
{
    std::expected<OllamaProvider, Error> OllamaProvider::create(Config config)
    {
        if (config.model.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "OllamaProvider requires a model name"});
        }
        if (config.dimensions == 0)
        {
            return std::unexpected(Error{.code = 0, .message = "OllamaProvider requires a nonzero dimensions"});
        }

        auto client = Providers::OllamaClient::create(Providers::OllamaClient::Config{
            .base_url = config.base_url,
            .token = config.token,
            .allow_remote = config.allow_remote,
        });
        if (!client)
        {
            return std::unexpected(client.error());
        }

        return OllamaProvider{std::move(config), std::move(*client)};
    }

    OllamaProvider::OllamaProvider(Config config, Providers::OllamaClient client)
        : config_{std::move(config)}, client_{std::move(client)}
    {
    }

    std::expected<std::vector<std::vector<float>>, Error> OllamaProvider::embed(std::span<const std::string_view> texts) const
    {
        auto vectors = client_.embed(config_.model, texts);
        if (!vectors)
        {
            return std::unexpected(vectors.error());
        }

        // Providers::OllamaClient speaks Ollama's raw wire shape and
        // doesn't know what dimensionality a caller expects — that check
        // belongs at the Embedding::Provider boundary, same place
        // HttpProvider::embed makes it for the OpenAI-compatible shape.
        for (const auto& vec : *vectors)
        {
            if (vec.size() != config_.dimensions)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "embedding dimension mismatch: expected " + std::to_string(config_.dimensions) + ", got " +
                        std::to_string(vec.size())});
            }
        }

        return vectors;
    }
} // namespace kaarne::Embedding
