// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Embedding/HttpProvider.hpp"

#include "kaarne/Net.hpp"

// httplib.h's own `if (SOME_TIMEOUT_MACRO > 0)` pattern trips MSVC's
// "conditional expression is constant" warning under /W4 — genuinely benign
// (it's comparing a compile-time constant by design) and not something we
// can fix by editing a vendored, CPM-fetched header. Scoped to this include
// only, so it can't mask a real C4127 from Kaarne's own code elsewhere.
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <utility>

namespace kaarne::Embedding
{
    std::expected<HttpProvider, Error> HttpProvider::create(Config config)
    {
        if (config.model.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "HttpProvider requires a model name"});
        }
        if (config.dimensions == 0)
        {
            return std::unexpected(Error{.code = 0, .message = "HttpProvider requires a nonzero dimensions"});
        }

        const std::string host = extract_host_from_base_url(config.base_url);
        if (!config.allow_remote && !is_loopback_address(host))
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "refusing a non-loopback embeddings base_url (" + config.base_url +
                    ") unless allow_remote is explicitly set — Kaarne does not silently send "
                    "source code to a third party"});
        }

        return HttpProvider{std::move(config)};
    }

    HttpProvider::HttpProvider(Config config) : config_{std::move(config)}
    {
    }

    std::expected<std::vector<std::vector<float>>, Error> HttpProvider::embed(std::span<const std::string_view> texts) const
    {
        if (texts.empty())
        {
            return std::vector<std::vector<float>>{};
        }

        httplib::Client client{config_.base_url};
        client.set_connection_timeout(10, 0);
        client.set_read_timeout(60, 0);
        if (!config_.token.empty())
        {
            client.set_bearer_token_auth(config_.token);
        }

        nlohmann::json input = nlohmann::json::array();
        for (const auto& text : texts)
        {
            input.push_back(std::string{text});
        }
        const nlohmann::json request_body{
            {"model", config_.model},
            {"input", input},
        };

        httplib::Result result;
        try
        {
            result = client.Post("/v1/embeddings", request_body.dump(), "application/json");
        }
        catch (const std::exception& e)
        {
            return std::unexpected(Error{.code = 0, .message = std::string{"embeddings request threw: "} + e.what()});
        }

        if (!result)
        {
            return std::unexpected(
                Error{.code = 0, .message = "embeddings request failed: " + httplib::to_string(result.error())});
        }
        if (result->status != 200)
        {
            return std::unexpected(Error{
                .code = result->status,
                .message = "embeddings endpoint returned HTTP " + std::to_string(result->status) + ": " + result->body});
        }

        nlohmann::json parsed;
        try
        {
            parsed = nlohmann::json::parse(result->body);
        }
        catch (const nlohmann::json::exception& e)
        {
            return std::unexpected(
                Error{.code = 0, .message = std::string{"embeddings response was not valid JSON: "} + e.what()});
        }

        if (!parsed.contains("data") || !parsed["data"].is_array())
        {
            return std::unexpected(Error{.code = 0, .message = "embeddings response missing `data` array"});
        }

        // Fill by each item's own `index` rather than array order — that's
        // the field the OpenAI-compatible contract actually documents for
        // matching outputs back to inputs; trusting array order alone would
        // silently mis-pair vectors with texts if a server ever reordered.
        std::vector<std::vector<float>> vectors(texts.size());
        std::vector<bool> filled(texts.size(), false);

        for (const auto& item : parsed["data"])
        {
            if (!item.contains("embedding") || !item["embedding"].is_array() || !item.contains("index") ||
                !item["index"].is_number_unsigned())
            {
                return std::unexpected(
                    Error{.code = 0, .message = "embeddings response item missing `embedding` or `index`"});
            }

            const auto index = item["index"].get<std::size_t>();
            if (index >= texts.size())
            {
                return std::unexpected(Error{.code = 0, .message = "embeddings response `index` out of range"});
            }

            std::vector<float> vec;
            vec.reserve(item["embedding"].size());
            for (const auto& value : item["embedding"])
            {
                vec.push_back(value.get<float>());
            }
            if (vec.size() != config_.dimensions)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "embedding dimension mismatch: expected " + std::to_string(config_.dimensions) +
                        ", got " + std::to_string(vec.size())});
            }

            vectors[index] = std::move(vec);
            filled[index] = true;
        }

        for (bool ok : filled)
        {
            if (!ok)
            {
                return std::unexpected(Error{.code = 0, .message = "embeddings response was missing one or more vectors"});
            }
        }

        return vectors;
    }
} // namespace kaarne::Embedding
