// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Providers/LlamaServerClient.hpp"

#include "kaarne/Net.hpp"

// Same MSVC /W4 accommodation as OllamaClient.cpp — see it for why.
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <utility>

namespace kaarne::Providers
{
    namespace
    {
        struct RawResponse
        {
            int status = 0;
            std::string body;
        };

        // One request, any status returned to the caller (health() needs the
        // 503). Transport failures and thrown exceptions become an Error with
        // code 0. `body` null = GET, otherwise a JSON POST.
        std::expected<RawResponse, Error> send(
            const std::string& base_url, const std::string& token, const char* path, const std::string* body, int read_timeout_sec)
        {
            httplib::Client client{base_url};
            client.set_connection_timeout(10, 0);
            client.set_read_timeout(read_timeout_sec, 0);
            if (!token.empty())
            {
                client.set_bearer_token_auth(token);
            }

            httplib::Result result;
            try
            {
                result = body != nullptr ? client.Post(path, *body, "application/json") : client.Get(path);
            }
            catch (const std::exception& e)
            {
                return std::unexpected(
                    Error{.code = 0, .message = std::string{"llama-server "} + path + " request threw: " + e.what()});
            }

            if (!result)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = std::string{"llama-server "} + path + " request failed: " + httplib::to_string(result.error())});
            }
            return RawResponse{.status = result->status, .body = result->body};
        }

        // Non-200 -> Error carrying the status; 200 -> parsed JSON (invalid
        // JSON -> Error code 0).
        std::expected<nlohmann::json, Error> parse_ok(const char* path, const RawResponse& response)
        {
            if (response.status != 200)
            {
                return std::unexpected(Error{
                    .code = response.status,
                    .message = std::string{"llama-server "} + path + " returned HTTP " + std::to_string(response.status) + ": " +
                        response.body});
            }
            // allow_exceptions=false: a malformed body is an expected failure, not an exception.
            nlohmann::json parsed = nlohmann::json::parse(response.body, nullptr, false);
            if (parsed.is_discarded())
            {
                return std::unexpected(
                    Error{.code = 0, .message = std::string{"llama-server "} + path + " response was not valid JSON"});
            }
            return parsed;
        }

        std::string string_field(const nlohmann::json& object, const char* key)
        {
            const auto it = object.find(key);
            return (it != object.end() && it->is_string()) ? it->get<std::string>() : std::string{};
        }
    } // namespace

    std::expected<LlamaServerClient, Error> LlamaServerClient::create(Config config)
    {
        const std::string host = extract_host_from_base_url(config.base_url);
        if (!config.allow_remote && !is_loopback_address(host))
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "refusing a non-loopback llama-server base_url (" + config.base_url +
                    ") unless allow_remote is explicitly set — Kaarne does not silently send "
                    "source code to a third party"});
        }

        return LlamaServerClient{std::move(config)};
    }

    LlamaServerClient::LlamaServerClient(Config config) : config_{std::move(config)}
    {
    }

    std::expected<LlamaServerClient::HealthState, Error> LlamaServerClient::health() const
    {
        const auto response = send(config_.base_url, config_.token, "/health", nullptr, 5);
        if (!response)
        {
            return std::unexpected(response.error());
        }
        if (response->status == 503)
        {
            // Documented: 503 {"error":{"code":503,"message":"Loading model"}}
            // while the model loads. Deliberately not parsing the body — older
            // builds word it differently ({"status":"loading model"}) and the
            // status code alone carries the meaning.
            return HealthState::Loading;
        }
        const auto parsed = parse_ok("/health", *response);
        if (!parsed)
        {
            return std::unexpected(parsed.error());
        }
        // Documented 200 body: {"status":"ok"}. A 200 that says anything else
        // is not "serving" — refuse to call it healthy.
        if (!parsed->is_object() || string_field(*parsed, "status") != "ok")
        {
            return std::unexpected(
                Error{.code = 200, .message = "llama-server /health returned 200 without status \"ok\": " + response->body});
        }
        return HealthState::Ok;
    }

    std::expected<LlamaServerClient::Props, Error> LlamaServerClient::props() const
    {
        const auto response = send(config_.base_url, config_.token, "/props", nullptr, 15);
        if (!response)
        {
            return std::unexpected(response.error());
        }
        const auto parsed = parse_ok("/props", *response);
        if (!parsed)
        {
            return std::unexpected(parsed.error());
        }
        if (!parsed->is_object())
        {
            return std::unexpected(Error{.code = 0, .message = "llama-server /props response was not a JSON object"});
        }

        const auto settings = parsed->find("default_generation_settings");
        if (settings == parsed->end() || !settings->is_object())
        {
            return std::unexpected(
                Error{.code = 0, .message = "llama-server /props response missing `default_generation_settings` object"});
        }
        const auto n_ctx = settings->find("n_ctx");
        if (n_ctx == settings->end() || !n_ctx->is_number_integer())
        {
            return std::unexpected(Error{
                .code = 0, .message = "llama-server /props response missing integer `default_generation_settings.n_ctx`"});
        }

        Props props;
        props.n_ctx_per_slot = n_ctx->get<int>();

        // total_slots: documented in current builds, absent in older ones.
        const auto slots = parsed->find("total_slots");
        if (slots != parsed->end() && slots->is_number_integer() && slots->get<int>() > 0)
        {
            props.total_slots = slots->get<int>();
            props.total_slots_reported = true;
        }

        props.model_alias = string_field(*parsed, "model_alias");
        props.model_path = string_field(*parsed, "model_path");
        props.build_info = string_field(*parsed, "build_info");
        return props;
    }

    std::expected<std::vector<std::string>, Error> LlamaServerClient::list_models() const
    {
        const auto response = send(config_.base_url, config_.token, "/v1/models", nullptr, 15);
        if (!response)
        {
            return std::unexpected(response.error());
        }
        const auto parsed = parse_ok("/v1/models", *response);
        if (!parsed)
        {
            return std::unexpected(parsed.error());
        }
        if (!parsed->is_object())
        {
            return std::unexpected(Error{.code = 0, .message = "llama-server /v1/models response was not a JSON object"});
        }

        std::vector<std::string> ids;
        const auto data = parsed->find("data");
        if (data != parsed->end() && data->is_array())
        {
            for (const auto& item : *data)
            {
                if (item.is_object())
                {
                    std::string id = string_field(item, "id");
                    if (!id.empty())
                    {
                        ids.push_back(std::move(id));
                    }
                }
            }
            return ids;
        }

        // Ollama-compat fallback: {"models":[{"name":...,"model":...}]}.
        const auto models = parsed->find("models");
        if (models != parsed->end() && models->is_array())
        {
            for (const auto& item : *models)
            {
                if (!item.is_object())
                {
                    continue;
                }
                std::string id = string_field(item, "model");
                if (id.empty())
                {
                    id = string_field(item, "name");
                }
                if (!id.empty())
                {
                    ids.push_back(std::move(id));
                }
            }
            return ids;
        }

        return std::unexpected(Error{.code = 0, .message = "llama-server /v1/models response missing `data` array"});
    }

    std::expected<std::size_t, Error> LlamaServerClient::tokenize(std::string_view text) const
    {
        const std::string request_body = nlohmann::json{{"content", std::string{text}}}.dump();
        const auto response = send(config_.base_url, config_.token, "/tokenize", &request_body, 30);
        if (!response)
        {
            return std::unexpected(response.error());
        }
        const auto parsed = parse_ok("/tokenize", *response);
        if (!parsed)
        {
            return std::unexpected(parsed.error());
        }
        const auto tokens = parsed->is_object() ? parsed->find("tokens") : parsed->end();
        if (tokens == parsed->end() || !tokens->is_array())
        {
            return std::unexpected(Error{.code = 0, .message = "llama-server /tokenize response missing `tokens` array"});
        }
        return tokens->size();
    }
} // namespace kaarne::Providers
