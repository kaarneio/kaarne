// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Embedding/Provider.hpp"
#include "kaarne/Error.hpp"

#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Embedding
{
    // OpenAI-compatible /v1/embeddings client. Works against Ollama's
    // compatibility endpoint, llama.cpp's llama-server, or anything else
    // speaking the same wire shape — Kaarne never couples to "Ollama"
    // specifically (Storage Layer plan, Decision D).
    //
    // httplib.h is a very large single header; it is included in exactly one
    // translation unit (HttpProvider.cpp), never here — see the third-party
    // include policy.
    class HttpProvider final : public Provider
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

        // Rejects a non-loopback base_url unless allow_remote is set — a
        // memory engine must not silently ship source code to a third party
        // because a config string had the wrong host in it (Storage Layer
        // plan, Decision D, caveat 2).
        [[nodiscard]] static std::expected<HttpProvider, Error> create(Config config);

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
        explicit HttpProvider(Config config);
        Config config_;
    };
} // namespace kaarne::Embedding
