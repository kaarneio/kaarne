// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/Runtime.hpp"

#include "kaarne/ModelHost/ServerRecipe.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cctype>
#include <climits>
#include <cmath>

// See Runtime.hpp. Pure: no OS call, no I/O.
namespace kaarne::ModelHost
{
    namespace
    {
        using nlohmann::json;

        // THE table: how each runtime key reaches each kind of server. Every
        // spelling here is UNVERIFIED against the installed Ollama / llama.cpp
        // versions -- verify them once,
        // then this is the only place to change. An empty cell = the key has
        // no such channel for that server.
        struct Knob
        {
            std::string_view key;          // runtime{} key
            std::string_view llama_flag;   // llama-server flag (verify in L-1)
            std::string_view llama_flag_2; // second flag carrying the same value (verify in L-1)
            std::string_view ollama_env;   // Ollama server environment variable (verify in L-1)
            std::string_view ollama_param; // Modelfile PARAMETER name (verify in L-1)
        };
        // Canonical key order = the order of this table.
        constexpr std::array<Knob, 11> kKnobs{{
            {"temperature", "--temp", "", "", "temperature"},
            {"topP", "--top-p", "", "", "top_p"},
            {"topK", "--top-k", "", "", "top_k"},
            {"minP", "--min-p", "", "", "min_p"},
            {"repeatPenalty", "--repeat-penalty", "", "", "repeat_penalty"},
            {"numPredict", "--n-predict", "", "", "num_predict"},
            {"gpuLayers", "-ngl", "", "", "num_gpu"},
            {"threads", "-t", "", "", "num_thread"},
            {"kvCacheType", "--cache-type-k", "--cache-type-v", "OLLAMA_KV_CACHE_TYPE", ""},
            {"flashAttention", "--flash-attn", "", "OLLAMA_FLASH_ATTENTION", ""}, // verify in L-1: newer llama.cpp takes on|off|auto
            {"keepAlive", "", "", "OLLAMA_KEEP_ALIVE", ""},
        }};

        [[nodiscard]] const Knob& knob(std::string_view key)
        {
            for (const Knob& k : kKnobs)
            {
                if (k.key == key)
                {
                    return k;
                }
            }
            return kKnobs.front(); // unreachable: callers pass table keys
        }

        // A set key, rendered once: `value` as JSON, `text` as the scalar a flag
        // / env / PARAMETER carries (nullopt = emit nothing: "auto", flash off).
        struct Item
        {
            std::string_view key;
            json value;
            std::optional<std::string> text;
        };

        [[nodiscard]] std::string number_text(double value)
        {
            return json(value).dump();
        }

        [[nodiscard]] std::vector<Item> set_items(const RuntimeSettings& s)
        {
            std::vector<Item> out;
            const auto count_item = [&](std::string_view key, const std::optional<CountOrAuto>& v) {
                if (!v)
                {
                    return;
                }
                out.push_back({key, v->automatic ? json("auto") : json(v->value),
                    v->automatic ? std::nullopt : std::optional<std::string>(std::to_string(v->value))});
            };
            if (s.temperature)
            {
                out.push_back({"temperature", json(*s.temperature), number_text(*s.temperature)});
            }
            if (s.top_p)
            {
                out.push_back({"topP", json(*s.top_p), number_text(*s.top_p)});
            }
            if (s.top_k)
            {
                out.push_back({"topK", json(*s.top_k), std::to_string(*s.top_k)});
            }
            if (s.min_p)
            {
                out.push_back({"minP", json(*s.min_p), number_text(*s.min_p)});
            }
            if (s.repeat_penalty)
            {
                out.push_back({"repeatPenalty", json(*s.repeat_penalty), number_text(*s.repeat_penalty)});
            }
            if (s.num_predict)
            {
                out.push_back({"numPredict", json(*s.num_predict), std::to_string(*s.num_predict)});
            }
            count_item("gpuLayers", s.gpu_layers);
            count_item("threads", s.threads);
            if (s.kv_cache_type)
            {
                const std::string name{kv_cache_type_name(*s.kv_cache_type)};
                out.push_back({"kvCacheType", json(name), name});
            }
            if (s.flash_attention)
            {
                out.push_back({"flashAttention", json(*s.flash_attention), *s.flash_attention ? std::optional<std::string>("1") : std::nullopt});
            }
            if (s.keep_alive)
            {
                out.push_back({"keepAlive", json(*s.keep_alive), *s.keep_alive});
            }
            return out;
        }

        [[nodiscard]] std::string key_error(std::string_view key, std::string_view rule)
        {
            return "\"" + std::string{key} + "\" must be " + std::string{rule};
        }

        [[nodiscard]] bool keep_alive_ok(const std::string& text)
        {
            if (text == "-1")
            {
                return true;
            }
            if (text.size() < 2 || text.size() > 10)
            {
                return false;
            }
            const char unit = text.back();
            if (unit != 's' && unit != 'm' && unit != 'h')
            {
                return false;
            }
            for (std::size_t i = 0; i + 1 < text.size(); ++i)
            {
                if (!std::isdigit(static_cast<unsigned char>(text[i])))
                {
                    return false;
                }
            }
            return true;
        }
    } // namespace

    std::string_view kv_cache_type_name(KvCacheType type)
    {
        switch (type)
        {
        case KvCacheType::f16:
            return "f16";
        case KvCacheType::q8_0:
            return "q8_0";
        case KvCacheType::q4_0:
            return "q4_0";
        }
        return "f16";
    }

    bool RuntimeSettings::empty() const
    {
        return *this == RuntimeSettings{};
    }

    std::expected<RuntimeSettings, std::string> parse_runtime(const json& value)
    {
        if (!value.is_object())
        {
            return std::unexpected(std::string("runtime must be an object"));
        }
        for (const auto& [key, ignored] : value.items())
        {
            (void)ignored;
            bool known = false;
            for (const Knob& k : kKnobs)
            {
                known = known || k.key == key;
            }
            if (!known)
            {
                return std::unexpected("unknown key \"" + key + "\"");
            }
        }

        RuntimeSettings out;
        const auto number = [&](const char* key, double lo, double hi, std::optional<double>& dest, std::string_view rule) -> std::optional<std::string> {
            const auto it = value.find(key);
            if (it == value.end())
            {
                return std::nullopt;
            }
            if (!it->is_number() || !std::isfinite(it->get<double>()) || it->get<double>() < lo || it->get<double>() > hi)
            {
                return key_error(key, rule);
            }
            dest = it->get<double>();
            return std::nullopt;
        };
        const auto integer = [&](const char* key, long long lo, std::optional<int>& dest, std::string_view rule) -> std::optional<std::string> {
            const auto it = value.find(key);
            if (it == value.end())
            {
                return std::nullopt;
            }
            if (!it->is_number_integer() || it->get<long long>() < lo || it->get<long long>() > INT_MAX)
            {
                return key_error(key, rule);
            }
            dest = static_cast<int>(it->get<long long>());
            return std::nullopt;
        };
        const auto count = [&](const char* key, long long lo, std::optional<CountOrAuto>& dest, std::string_view rule) -> std::optional<std::string> {
            const auto it = value.find(key);
            if (it == value.end())
            {
                return std::nullopt;
            }
            if (it->is_string() && it->get<std::string>() == "auto")
            {
                dest = CountOrAuto{.automatic = true, .value = 0};
                return std::nullopt;
            }
            if (!it->is_number_integer() || it->get<long long>() < lo || it->get<long long>() > INT_MAX)
            {
                return key_error(key, rule);
            }
            dest = CountOrAuto{.automatic = false, .value = static_cast<int>(it->get<long long>())};
            return std::nullopt;
        };

        std::optional<std::string> error;
        if ((error = number("temperature", 0.0, 2.0, out.temperature, "a number 0..2")) || (error = number("topP", 0.0, 1.0, out.top_p, "a number 0..1"))
            || (error = integer("topK", 0, out.top_k, "an integer >= 0")) || (error = number("minP", 0.0, 1.0, out.min_p, "a number 0..1"))
            || (error = number("repeatPenalty", 0.0, 1.0e6, out.repeat_penalty, "a number >= 0"))
            || (error = integer("numPredict", -1, out.num_predict, "an integer >= -1"))
            || (error = count("gpuLayers", 0, out.gpu_layers, "an integer >= 0 or \"auto\""))
            || (error = count("threads", 1, out.threads, "an integer >= 1 or \"auto\"")))
        {
            return std::unexpected(*error);
        }
        if (const auto it = value.find("kvCacheType"); it != value.end())
        {
            const std::string text = it->is_string() ? it->get<std::string>() : std::string{};
            if (text == "f16")
            {
                out.kv_cache_type = KvCacheType::f16;
            }
            else if (text == "q8_0")
            {
                out.kv_cache_type = KvCacheType::q8_0;
            }
            else if (text == "q4_0")
            {
                out.kv_cache_type = KvCacheType::q4_0;
            }
            else
            {
                return std::unexpected(key_error("kvCacheType", "\"f16\", \"q8_0\" or \"q4_0\""));
            }
        }
        if (const auto it = value.find("flashAttention"); it != value.end())
        {
            if (!it->is_boolean())
            {
                return std::unexpected(key_error("flashAttention", "true or false"));
            }
            out.flash_attention = it->get<bool>();
        }
        if (const auto it = value.find("keepAlive"); it != value.end())
        {
            std::string text;
            if (it->is_string())
            {
                text = it->get<std::string>();
            }
            else if (it->is_number_integer() && it->get<long long>() == -1)
            {
                text = "-1";
            }
            if (!keep_alive_ok(text))
            {
                return std::unexpected(key_error("keepAlive", "a duration like \"30m\" (digits then s, m or h) or -1"));
            }
            out.keep_alive = text;
        }
        return out;
    }

    std::optional<std::string> check_runtime_for_kind(ServerKind kind, const RuntimeSettings& settings)
    {
        if (kind == ServerKind::ollama)
        {
            if (settings.kv_cache_type && *settings.kv_cache_type != KvCacheType::f16 && settings.flash_attention != true)
            {
                return std::string("\"kvCacheType\" ") + std::string{kv_cache_type_name(*settings.kv_cache_type)}
                    + " needs \"flashAttention\": true on an ollama server (Ollama ignores a quantised cache without it)";
            }
            return std::nullopt;
        }
        if (settings.keep_alive)
        {
            return std::string("\"keepAlive\" is not supported by llama_server (it has no such setting; refused rather than dropped)");
        }
        return std::nullopt;
    }

    std::expected<RuntimeSettings, std::string> parse_runtime(const json& value, ServerKind kind)
    {
        auto parsed = parse_runtime(value);
        if (!parsed)
        {
            return parsed;
        }
        if (const auto error = check_runtime_for_kind(kind, *parsed))
        {
            return std::unexpected(*error);
        }
        return parsed;
    }

    json to_json(const RuntimeSettings& settings)
    {
        json out = json::object();
        for (const Item& item : set_items(settings))
        {
            out[std::string{item.key}] = item.value;
        }
        return out;
    }

    RuntimeSettings merge(const RuntimeSettings& base, const RuntimeSettings& patch)
    {
        RuntimeSettings out = base;
        const auto take = [](auto& dest, const auto& from) {
            if (from)
            {
                dest = from;
            }
        };
        take(out.temperature, patch.temperature);
        take(out.top_p, patch.top_p);
        take(out.top_k, patch.top_k);
        take(out.min_p, patch.min_p);
        take(out.repeat_penalty, patch.repeat_penalty);
        take(out.num_predict, patch.num_predict);
        take(out.gpu_layers, patch.gpu_layers);
        take(out.threads, patch.threads);
        take(out.kv_cache_type, patch.kv_cache_type);
        take(out.flash_attention, patch.flash_attention);
        take(out.keep_alive, patch.keep_alive);
        return out;
    }

    bool restart_required(ServerKind kind, const RuntimeSettings& old_settings, const RuntimeSettings& new_settings)
    {
        if (old_settings == new_settings)
        {
            return false;
        }
        if (kind != ServerKind::ollama)
        {
            return true;
        }
        // Ollama: neutralise the sampling keys; anything still different restarts.
        RuntimeSettings a = old_settings;
        RuntimeSettings b = new_settings;
        for (RuntimeSettings* s : {&a, &b})
        {
            s->temperature.reset();
            s->top_p.reset();
            s->top_k.reset();
            s->min_p.reset();
            s->repeat_penalty.reset();
            s->num_predict.reset();
        }
        return a != b;
    }

    std::vector<std::string> llama_server_runtime_args(const RuntimeSettings& settings)
    {
        std::vector<std::string> args;
        for (const Item& item : set_items(settings))
        {
            const Knob& k = knob(item.key);
            if (k.llama_flag.empty() || !item.text)
            {
                continue;
            }
            // flashAttention's text is "1" only to say "on": the flag has no value.
            if (item.key == "flashAttention")
            {
                args.emplace_back(k.llama_flag);
                continue;
            }
            args.emplace_back(k.llama_flag);
            args.push_back(*item.text);
            if (!k.llama_flag_2.empty())
            {
                args.emplace_back(k.llama_flag_2);
                args.push_back(*item.text);
            }
        }
        return args;
    }

    std::vector<std::pair<std::string, std::string>> ollama_runtime_env(const RuntimeSettings& settings)
    {
        std::vector<std::pair<std::string, std::string>> env;
        for (const Item& item : set_items(settings))
        {
            const Knob& k = knob(item.key);
            if (k.ollama_env.empty())
            {
                continue;
            }
            if (item.key == "flashAttention")
            {
                env.emplace_back(std::string{k.ollama_env}, item.text ? "1" : "0");
                continue;
            }
            if (item.text)
            {
                env.emplace_back(std::string{k.ollama_env}, *item.text);
            }
        }
        return env;
    }

    std::vector<std::pair<std::string, std::string>> ollama_modelfile_parameters(const RuntimeSettings& settings)
    {
        std::vector<std::pair<std::string, std::string>> params;
        for (const Item& item : set_items(settings))
        {
            const Knob& k = knob(item.key);
            if (!k.ollama_param.empty() && item.text)
            {
                params.emplace_back(std::string{k.ollama_param}, *item.text);
            }
        }
        return params;
    }

    std::vector<AppliedKnob> applied_knobs(ServerKind kind, const RuntimeSettings& settings)
    {
        std::vector<AppliedKnob> out;
        for (const Item& item : set_items(settings))
        {
            const Knob& k = knob(item.key);
            std::string via = "unsupported";
            if (kind == ServerKind::ollama)
            {
                via = !k.ollama_env.empty() ? "env" : (!k.ollama_param.empty() ? "modelfile" : "unsupported");
            }
            else if (!k.llama_flag.empty())
            {
                via = "flag";
            }
            out.push_back({std::string{item.key}, std::move(via), item.value.dump()});
        }
        return out;
    }
} // namespace kaarne::ModelHost
