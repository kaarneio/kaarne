// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Embedding/Provider.hpp"
#include "kaarne/Error.hpp"
#include "kaarne/Providers/OllamaClient.hpp"

#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Embedding
{
    // Embedding::Provider backed by Ollama's own native /api/embed
    // endpoint (via Providers::OllamaClient) rather than the
    // OpenAI-compatible /v1/embeddings shape HttpProvider speaks. Ollama
    // exposes BOTH shapes; this class is what
    // makes the native one a real, selectable alternative rather than
    // dead code ("an Ollama-backed provider and the
    // existing HTTP provider are interchangeable behind the shared config
    // surface"). See Providers/AiConfig.hpp for how a deployment picks
    // this over HttpProvider (KAARNE_EMBEDDING_PROVIDER=ollama).
    class OllamaProvider final : public Provider
    {
    public:
        struct Config
        {
            std::string base_url = "http://localhost:11434"; // no trailing slash
            std::string model;
            std::size_t dimensions = 0; // must match the model's real output size
            std::string token;          // empty = no Authorization header sent
            bool allow_remote = false;  // opt-in required for a non-loopback base_url
        };

        // Rejects a non-loopback base_url unless allow_remote is set —
        // delegated to Providers::OllamaClient::create, same policy
        // HttpProvider::create enforces independently.
        [[nodiscard]] static std::expected<OllamaProvider, Error> create(Config config);

        [[nodiscard]] std::expected<std::vector<std::vector<float>>, Error>
        embed(std::span<const std::string_view> texts) const override;

        [[nodiscard]] std::string_view model() const override
        {
            return config_.model;
        }

        [[nodiscard]] std::size_t dimensions() const override
        {
            return config_.dimensions;
        }

    private:
        OllamaProvider(Config config, Providers::OllamaClient client);
        Config config_;
        Providers::OllamaClient client_;
    };
} // namespace kaarne::Embedding
