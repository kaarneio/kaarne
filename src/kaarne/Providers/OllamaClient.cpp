// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Providers/OllamaClient.hpp"

#include "kaarne/Net.hpp"

// httplib.h's own `if (SOME_TIMEOUT_MACRO > 0)` pattern trips MSVC's
// "conditional expression is constant" warning under /W4 — same
// accommodation as Embedding/HttpProvider.cpp, scoped to this include only.
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <sstream>
#include <utility>

namespace kaarne::Providers
{
    std::expected<OllamaClient, Error> OllamaClient::create(Config config)
    {
        const std::string host = extract_host_from_base_url(config.base_url);
        if (!config.allow_remote && !is_loopback_address(host))
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "refusing a non-loopback Ollama base_url (" + config.base_url +
                    ") unless allow_remote is explicitly set — Kaarne does not silently send "
                    "source code to a third party"});
        }

        return OllamaClient{std::move(config)};
    }

    OllamaClient::OllamaClient(Config config) : config_{std::move(config)}
    {
    }

    std::expected<std::vector<std::vector<float>>, Error> OllamaClient::embed(
        std::string_view model, std::span<const std::string_view> texts) const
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
            {"model", std::string{model}},
            {"input", input},
        };

        httplib::Result result;
        try
        {
            result = client.Post("/api/embed", request_body.dump(), "application/json");
        }
        catch (const std::exception& e)
        {
            return std::unexpected(Error{.code = 0, .message = std::string{"ollama /api/embed request threw: "} + e.what()});
        }

        if (!result)
        {
            return std::unexpected(
                Error{.code = 0, .message = "ollama /api/embed request failed: " + httplib::to_string(result.error())});
        }
        if (result->status != 200)
        {
            return std::unexpected(Error{
                .code = result->status,
                .message = "ollama /api/embed returned HTTP " + std::to_string(result->status) + ": " + result->body});
        }

        nlohmann::json parsed;
        try
        {
            parsed = nlohmann::json::parse(result->body);
        }
        catch (const nlohmann::json::exception& e)
        {
            return std::unexpected(
                Error{.code = 0, .message = std::string{"ollama /api/embed response was not valid JSON: "} + e.what()});
        }

        if (!parsed.contains("embeddings") || !parsed["embeddings"].is_array())
        {
            return std::unexpected(Error{.code = 0, .message = "ollama /api/embed response missing `embeddings` array"});
        }

        const auto& embeddings = parsed["embeddings"];
        if (embeddings.size() != texts.size())
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "ollama /api/embed returned " + std::to_string(embeddings.size()) + " vectors for " +
                    std::to_string(texts.size()) + " inputs — array-order correlation broke"});
        }

        std::vector<std::vector<float>> vectors;
        vectors.reserve(texts.size());
        for (const auto& item : embeddings)
        {
            if (!item.is_array())
            {
                return std::unexpected(Error{.code = 0, .message = "ollama /api/embed response item was not an array"});
            }
            std::vector<float> vec;
            vec.reserve(item.size());
            for (const auto& value : item)
            {
                vec.push_back(value.get<float>());
            }
            vectors.push_back(std::move(vec));
        }

        return vectors;
    }

    std::expected<std::string, Error> OllamaClient::generate(
        std::string_view model, std::string_view prompt, std::string_view system, const GenerateOptions& options) const
    {
        httplib::Client client{config_.base_url};
        client.set_connection_timeout(10, 0);
        // Generation is genuinely slower than embedding a short batch of
        // texts — a local model producing a few hundred tokens can take
        // well past embed()'s 60s budget on modest hardware, so this gets
        // its own, longer one rather than sharing embed()'s constant.
        client.set_read_timeout(180, 0);
        if (!config_.token.empty())
        {
            client.set_bearer_token_auth(config_.token);
        }

        nlohmann::json request_body{
            {"model", std::string{model}},
            {"prompt", std::string{prompt}},
            {"stream", false},
        };
        if (!system.empty())
        {
            request_body["system"] = std::string{system};
        }
        if (options.num_ctx.has_value())
        {
            request_body["options"] = nlohmann::json{{"num_ctx", *options.num_ctx}};
        }

        httplib::Result result;
        try
        {
            result = client.Post("/api/generate", request_body.dump(), "application/json");
        }
        catch (const std::exception& e)
        {
            return std::unexpected(Error{.code = 0, .message = std::string{"ollama /api/generate request threw: "} + e.what()});
        }

        if (!result)
        {
            return std::unexpected(
                Error{.code = 0, .message = "ollama /api/generate request failed: " + httplib::to_string(result.error())});
        }
        if (result->status != 200)
        {
            return std::unexpected(Error{
                .code = result->status,
                .message = "ollama /api/generate returned HTTP " + std::to_string(result->status) + ": " + result->body});
        }

        nlohmann::json parsed;
        try
        {
            parsed = nlohmann::json::parse(result->body);
        }
        catch (const nlohmann::json::exception& e)
        {
            return std::unexpected(
                Error{.code = 0, .message = std::string{"ollama /api/generate response was not valid JSON: "} + e.what()});
        }

        if (!parsed.contains("response") || !parsed["response"].is_string())
        {
            return std::unexpected(Error{.code = 0, .message = "ollama /api/generate response missing `response` string"});
        }

        return parsed["response"].get<std::string>();
    }

    std::expected<std::vector<std::string>, Error> OllamaClient::list_models() const
    {
        httplib::Client client{config_.base_url};
        client.set_connection_timeout(10, 0);
        client.set_read_timeout(15, 0);
        if (!config_.token.empty())
        {
            client.set_bearer_token_auth(config_.token);
        }

        httplib::Result result;
        try
        {
            result = client.Get("/api/tags");
        }
        catch (const std::exception& e)
        {
            return std::unexpected(Error{.code = 0, .message = std::string{"ollama /api/tags request threw: "} + e.what()});
        }

        if (!result)
        {
            return std::unexpected(
                Error{.code = 0, .message = "ollama /api/tags request failed: " + httplib::to_string(result.error())});
        }
        if (result->status != 200)
        {
            return std::unexpected(Error{
                .code = result->status,
                .message = "ollama /api/tags returned HTTP " + std::to_string(result->status) + ": " + result->body});
        }

        nlohmann::json parsed;
        try
        {
            parsed = nlohmann::json::parse(result->body);
        }
        catch (const nlohmann::json::exception& e)
        {
            return std::unexpected(
                Error{.code = 0, .message = std::string{"ollama /api/tags response was not valid JSON: "} + e.what()});
        }

        if (!parsed.contains("models") || !parsed["models"].is_array())
        {
            return std::unexpected(Error{.code = 0, .message = "ollama /api/tags response missing `models` array"});
        }

        std::vector<std::string> names;
        for (const auto& item : parsed["models"])
        {
            if (item.is_object() && item.contains("name") && item["name"].is_string())
            {
                names.push_back(item["name"].get<std::string>());
            }
        }
        return names;
    }

    namespace
    {
        // Shared request/parse path for the introspection methods: one HTTP
        // call (GET when `post_body` is null, else a JSON POST), a 200
        // check, and a JSON parse. `endpoint` is the path, used in errors.
        std::expected<nlohmann::json, Error> request_json(
            const std::string& base_url, const std::string& token, const char* endpoint, const std::string* post_body, int read_timeout_sec)
        {
            httplib::Client client{base_url};
            client.set_connection_timeout(10, 0);
            client.set_read_timeout(read_timeout_sec, 0);
            if (!token.empty())
            {
                client.set_bearer_token_auth(token);
            }

            const std::string label = std::string{"ollama "} + endpoint;
            httplib::Result result;
            try
            {
                result = post_body != nullptr ? client.Post(endpoint, *post_body, "application/json") : client.Get(endpoint);
            }
            catch (const std::exception& e)
            {
                return std::unexpected(Error{.code = 0, .message = label + " request threw: " + e.what()});
            }

            if (!result)
            {
                return std::unexpected(Error{.code = 0, .message = label + " request failed: " + httplib::to_string(result.error())});
            }
            if (result->status != 200)
            {
                return std::unexpected(
                    Error{.code = result->status, .message = label + " returned HTTP " + std::to_string(result->status) + ": " + result->body});
            }

            try
            {
                return nlohmann::json::parse(result->body);
            }
            catch (const nlohmann::json::exception& e)
            {
                return std::unexpected(Error{.code = 0, .message = label + " response was not valid JSON: " + e.what()});
            }
        }

        // An integral JSON number (signed, unsigned, or a whole-valued float
        // such as 4096.0) as int64; anything else — string, bool, null,
        // fractional, out of range — is "not a usable integer".
        std::optional<std::int64_t> json_int(const nlohmann::json& value)
        {
            if (value.is_number_integer())
            {
                if (value.is_number_unsigned() &&
                    value.get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                {
                    return std::nullopt;
                }
                return value.get<std::int64_t>();
            }
            if (value.is_number_float())
            {
                const double d = value.get<double>();
                if (d >= 0.0 && d < 9.0e18 && d == std::floor(d))
                {
                    return static_cast<std::int64_t>(d);
                }
            }
            return std::nullopt;
        }

        // model_info's context length key is architecture-prefixed
        // ("<general.architecture>.context_length"). Prefer the exact key;
        // otherwise accept any "*.context_length" (some converted models
        // carry an architecture string that differs from the key prefix).
        std::optional<std::int64_t> context_length_from_model_info(const nlohmann::json& info)
        {
            if (!info.is_object())
            {
                return std::nullopt;
            }
            const auto arch = info.find("general.architecture");
            if (arch != info.end() && arch->is_string())
            {
                const auto exact = info.find(arch->get<std::string>() + ".context_length");
                if (exact != info.end())
                {
                    if (const auto v = json_int(*exact))
                    {
                        return v;
                    }
                }
            }
            constexpr std::string_view suffix = ".context_length";
            for (const auto& [key, value] : info.items())
            {
                if (key.size() > suffix.size() && std::string_view{key}.ends_with(suffix))
                {
                    if (const auto v = json_int(value))
                    {
                        return v;
                    }
                }
            }
            return std::nullopt;
        }

        // `parameters` is a Modelfile-style text block, one "<key> <value>"
        // per line ("num_ctx                        8192"). The last well-formed
        // num_ctx line wins.
        std::optional<std::int64_t> num_ctx_from_parameters(const std::string& text)
        {
            std::optional<std::int64_t> found;
            std::size_t pos = 0;
            while (pos <= text.size())
            {
                std::size_t end = text.find('\n', pos);
                if (end == std::string::npos)
                {
                    end = text.size();
                }
                std::istringstream line{text.substr(pos, end - pos)};
                std::string key;
                std::string value;
                std::string extra;
                if ((line >> key >> value) && key == "num_ctx" && !(line >> extra) && !value.empty() &&
                    std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }) && value.size() <= 18)
                {
                    found = std::stoll(value);
                }
                pos = end + 1;
            }
            return found;
        }
    } // namespace

    std::expected<std::string, Error> OllamaClient::version() const
    {
        auto parsed = request_json(config_.base_url, config_.token, "/api/version", nullptr, 15);
        if (!parsed)
        {
            return std::unexpected(std::move(parsed.error()));
        }
        if (!parsed->is_object() || !parsed->contains("version") || !(*parsed)["version"].is_string())
        {
            return std::unexpected(Error{.code = 0, .message = "ollama /api/version response missing `version` string"});
        }
        return (*parsed)["version"].get<std::string>();
    }

    std::expected<ModelShow, Error> OllamaClient::show(std::string_view model) const
    {
        const std::string body = nlohmann::json{{"model", std::string{model}}}.dump();
        auto parsed = request_json(config_.base_url, config_.token, "/api/show", &body, 30);
        if (!parsed)
        {
            return std::unexpected(std::move(parsed.error()));
        }
        // A real /api/show answer carries at least one of these; an object
        // with none of them is not a /api/show answer at all.
        if (!parsed->is_object() ||
            !(parsed->contains("model_info") || parsed->contains("parameters") || parsed->contains("capabilities")))
        {
            return std::unexpected(Error{
                .code = 0, .message = "ollama /api/show response had none of `model_info`, `parameters` or `capabilities`"});
        }

        ModelShow out;
        if (const auto it = parsed->find("model_info"); it != parsed->end())
        {
            out.context_length = context_length_from_model_info(*it);
        }
        if (const auto it = parsed->find("parameters"); it != parsed->end() && it->is_string())
        {
            out.num_ctx = num_ctx_from_parameters(it->get<std::string>());
        }
        if (const auto it = parsed->find("capabilities"); it != parsed->end() && it->is_array())
        {
            for (const auto& item : *it)
            {
                if (item.is_string())
                {
                    out.capabilities.push_back(item.get<std::string>());
                }
            }
        }
        return out;
    }

    std::expected<std::vector<LoadedModel>, Error> OllamaClient::ps() const
    {
        auto parsed = request_json(config_.base_url, config_.token, "/api/ps", nullptr, 15);
        if (!parsed)
        {
            return std::unexpected(std::move(parsed.error()));
        }
        if (!parsed->is_object() || !parsed->contains("models") || !(*parsed)["models"].is_array())
        {
            return std::unexpected(Error{.code = 0, .message = "ollama /api/ps response missing `models` array"});
        }

        const auto string_field = [](const nlohmann::json& obj, const char* key) -> std::string {
            const auto it = obj.find(key);
            return it != obj.end() && it->is_string() ? it->get<std::string>() : std::string{};
        };

        std::vector<LoadedModel> models;
        for (const auto& item : (*parsed)["models"])
        {
            if (!item.is_object())
            {
                continue;
            }
            LoadedModel entry;
            entry.name = string_field(item, "name");
            if (entry.name.empty())
            {
                entry.name = string_field(item, "model");
            }
            if (entry.name.empty())
            {
                continue;
            }
            if (const auto it = item.find("size"); it != item.end())
            {
                entry.size = json_int(*it).value_or(0);
            }
            if (const auto it = item.find("size_vram"); it != item.end())
            {
                entry.size_vram = json_int(*it).value_or(0);
            }
            if (const auto it = item.find("context_length"); it != item.end())
            {
                entry.context_length = json_int(*it);
            }
            entry.expires_at = string_field(item, "expires_at");
            models.push_back(std::move(entry));
        }
        return models;
    }
} // namespace kaarne::Providers
