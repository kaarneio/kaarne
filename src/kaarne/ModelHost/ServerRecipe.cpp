// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/ServerRecipe.hpp"

#include <climits>
#include <cstdint>

// See ServerRecipe.hpp. Pure: no OS call, no I/O.
namespace kaarne::ModelHost
{
    namespace
    {
        [[nodiscard]] std::unexpected<Error> invalid(std::string message)
        {
            return std::unexpected(Error{.code = 0, .message = "model server recipe: " + std::move(message)});
        }

        [[nodiscard]] bool has_space_or_control(std::string_view text)
        {
            for (const char c : text)
            {
                const auto u = static_cast<unsigned char>(c);
                if (u <= 0x20 || u == 0x7f)
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] bool has_control(std::string_view text)
        {
            for (const char c : text)
            {
                const auto u = static_cast<unsigned char>(c);
                if (u < 0x20 || u == 0x7f)
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] bool is_ipv6_literal(std::string_view host) { return host.find(':') != std::string_view::npos; }

        // "<host>:<port>" with an IPv6 literal bracketed.
        [[nodiscard]] std::string host_port(std::string_view host, int port)
        {
            std::string out = is_ipv6_literal(host) ? "[" + std::string{host} + "]" : std::string{host};
            return out + ":" + std::to_string(port);
        }
    } // namespace

    std::string_view server_kind_name(ServerKind kind)
    {
        return kind == ServerKind::ollama ? "ollama" : "llama_server";
    }

    std::string_view default_binary(ServerKind kind)
    {
        return kind == ServerKind::ollama ? "ollama" : "llama-server";
    }

    std::string probe_host_for_bind(std::string_view bind)
    {
        if (bind.size() >= 2 && bind.front() == '[' && bind.back() == ']')
        {
            bind = bind.substr(1, bind.size() - 2);
        }
        if (bind.empty() || bind == "0.0.0.0")
        {
            return "127.0.0.1";
        }
        if (bind == "::")
        {
            return "[::1]";
        }
        return is_ipv6_literal(bind) ? "[" + std::string{bind} + "]" : std::string{bind};
    }

    std::string redact_secret(std::string_view text, std::string_view secret)
    {
        std::string out;
        if (secret.empty())
        {
            return std::string{text};
        }
        out.reserve(text.size());
        std::size_t pos = 0;
        while (true)
        {
            const std::size_t hit = text.find(secret, pos);
            if (hit == std::string_view::npos)
            {
                out.append(text.substr(pos));
                return out;
            }
            out.append(text.substr(pos, hit - pos));
            out.append(kRedacted);
            pos = hit + secret.size();
        }
    }

    std::expected<std::string, Error> render_modelfile(std::string_view model, const RuntimeSettings& runtime)
    {
        if (model.empty() || has_control(model))
        {
            return invalid("render_modelfile: the model name must be non-empty and free of control characters");
        }
        std::string text = "FROM " + std::string{model} + "\n";
        for (const auto& [name, value] : ollama_modelfile_parameters(runtime))
        {
            text += "PARAMETER " + name + " " + value + "\n";
        }
        return text;
    }

    std::expected<Recipe, Error> build_recipe(const DesiredState& desired)
    {
        if (desired.context_tokens <= 0)
        {
            return invalid("context_tokens must be > 0 (got " + std::to_string(desired.context_tokens) + ")");
        }
        if (desired.parallel < 1)
        {
            return invalid("parallel must be >= 1 (got " + std::to_string(desired.parallel) + ")");
        }
        if (desired.port < 1 || desired.port > 65535)
        {
            return invalid("port must be 1..65535 (got " + std::to_string(desired.port) + ")");
        }
        if (desired.bind.empty() || has_space_or_control(desired.bind))
        {
            return invalid("bind must be a non-empty address without spaces");
        }
        if (const auto runtime_error = check_runtime_for_kind(desired.kind, desired.runtime))
        {
            return invalid("runtime: " + *runtime_error);
        }
        if (desired.kind == ServerKind::ollama && has_control(desired.model_store))
        {
            return invalid("model_store contains a control character");
        }
        if (has_space_or_control(desired.api_key))
        {
            // Never echo it -- only say what is wrong with it.
            return invalid("api_key contains a space or control character");
        }

        std::string bind = desired.bind;
        if (bind.size() >= 2 && bind.front() == '[' && bind.back() == ']')
        {
            bind = bind.substr(1, bind.size() - 2);
        }

        Recipe recipe;
        Platform::CommandSpec& spec = recipe.command;
        spec.program = Platform::CommandArg(desired.binary.empty() ? std::string{default_binary(desired.kind)} : desired.binary);

        if (desired.kind == ServerKind::ollama)
        {
            if (!desired.api_key.empty())
            {
                return invalid("ollama has no API key support; refusing to start it with api_key set "
                               "(the server would be open while the caller believes it is protected)");
            }
            spec.args = {"serve"};
            spec.env_overrides = {
                {"OLLAMA_HOST", host_port(bind, desired.port)},
                {"OLLAMA_CONTEXT_LENGTH", std::to_string(desired.context_tokens)},
                {"OLLAMA_NUM_PARALLEL", std::to_string(desired.parallel)},
            };
            if (!desired.model_store.empty())
            {
                spec.env_overrides.emplace_back("OLLAMA_MODELS", desired.model_store);
            }
            for (auto& entry : ollama_runtime_env(desired.runtime))
            {
                spec.env_overrides.push_back(std::move(entry));
            }
        }
        else
        {
            if (desired.model.empty())
            {
                return invalid("llama_server needs a model (a .gguf file or a Hugging Face repo)");
            }
            if (desired.model_source == ModelSource::file && desired.model.starts_with(kStoreModelPrefix))
            {
                return invalid("model \"" + desired.model + "\" names the model store and was not resolved to a file before the recipe was built");
            }
            const std::int64_t total_ctx = static_cast<std::int64_t>(desired.context_tokens) * desired.parallel;
            if (total_ctx > INT_MAX)
            {
                return invalid("context_tokens x parallel = " + std::to_string(total_ctx) + " exceeds llama-server's int range");
            }
            spec.args.emplace_back(desired.model_source == ModelSource::hf_repo ? "-hf" : "-m");
            spec.args.emplace_back(desired.model);
            spec.args.emplace_back("--ctx-size");
            spec.args.emplace_back(std::to_string(total_ctx));
            spec.args.emplace_back("--parallel");
            spec.args.emplace_back(std::to_string(desired.parallel));
            spec.args.emplace_back("--host");
            spec.args.emplace_back(bind);
            spec.args.emplace_back("--port");
            spec.args.emplace_back(std::to_string(desired.port));
            if (!desired.api_key.empty())
            {
                // LLAMA_API_KEY is the documented environment spelling of --api-key (llama.cpp tools/server README):
                // the key stays out of the child's argv, which any same-user process listing can read.
                spec.env_overrides.emplace_back("LLAMA_API_KEY", desired.api_key);
            }
            spec.args.emplace_back("--jinja");
            for (auto& arg : llama_server_runtime_args(desired.runtime))
            {
                spec.args.emplace_back(std::move(arg));
            }
        }

        // The display copy: the key is in the child's environment, never its argv; the literal pass is a backstop.
        const Platform::CommandSpec& display = spec;
        recipe.display_command_line = redact_secret(Platform::native_command_line(display), desired.api_key);
        for (const auto& [name, value] : spec.env_overrides)
        {
            recipe.display_env.emplace_back(name, redact_secret(value, desired.api_key));
        }
        recipe.health_base_url = "http://" + probe_host_for_bind(bind) + ":" + std::to_string(desired.port);
        return recipe;
    }
} // namespace kaarne::ModelHost
