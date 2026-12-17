// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The per-model
// runtime settings: ONE shape (`runtime{}`), ONE strict validator, three
// homes (the endpoint row, a model_apply `desired.runtime`, a
// model-host.json `servers[].runtime`). Pure: no OS call, no I/O, no secret.
//
//   { "temperature": 0.6, "topP": 0.95, "topK": 20, "minP": 0.0,
//     "repeatPenalty": 1.05, "numPredict": -1,
//     "gpuLayers": 24 | "auto", "threads": 20 | "auto",
//     "kvCacheType": "f16" | "q8_0" | "q4_0", "flashAttention": true,
//     "keepAlive": "30m" }
//
// STRICT, fail closed: an unknown key, a wrong type, an
// out-of-range number and a combination the server would silently ignore are
// errors that name the key. Nothing is defaulted for a present-but-wrong
// value; an absent key is simply not set (the server keeps its own default).
//
//   * kvCacheType other than f16 without flashAttention: refused for Ollama
//     (the server would ignore it).
//   * keepAlive on a llama_server entry: refused (llama-server has no such
//     knob; a key the runtime cannot honour is an error, not a silent drop).
//
// HOW A KNOB REACHES THE SERVER is one constexpr table (kKnobs, Runtime.cpp):
// llama-server flag(s), Ollama environment variable or Modelfile PARAMETER.
// Every spelling in it is unverified until the flags have been checked
// against the installed versions; the table is the only place to edit then.

#include <nlohmann/json_fwd.hpp>

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::ModelHost
{
    enum class ServerKind; // ServerRecipe.hpp

    // An integer, or "auto" (the server picks).
    struct CountOrAuto
    {
        bool automatic = true;
        int value = 0; // meaningful only when !automatic
        [[nodiscard]] bool operator==(const CountOrAuto&) const = default;
    };

    enum class KvCacheType
    {
        f16,
        q8_0,
        q4_0,
    };
    [[nodiscard]] std::string_view kv_cache_type_name(KvCacheType type);

    struct RuntimeSettings
    {
        std::optional<double> temperature;    // 0..2
        std::optional<double> top_p;          // 0..1
        std::optional<int> top_k;             // >= 0
        std::optional<double> min_p;          // 0..1
        std::optional<double> repeat_penalty; // >= 0
        std::optional<int> num_predict;       // >= -1
        std::optional<CountOrAuto> gpu_layers; // >= 0 | auto
        std::optional<CountOrAuto> threads;    // >= 1 | auto
        std::optional<KvCacheType> kv_cache_type;
        std::optional<bool> flash_attention;
        std::optional<std::string> keep_alive; // ^\d+(s|m|h)$ or "-1"

        [[nodiscard]] bool empty() const;
        [[nodiscard]] bool operator==(const RuntimeSettings&) const = default;
    };

    // Shape, type and range only (no server kind known). The error names the
    // key: `unknown key "x"`, `"topP" must be a number 0..1`, ...
    [[nodiscard]] std::expected<RuntimeSettings, std::string> parse_runtime(const nlohmann::json& value);

    // The rules that depend on the server kind (see the file comment).
    // nullopt = fine.
    [[nodiscard]] std::optional<std::string> check_runtime_for_kind(ServerKind kind, const RuntimeSettings& settings);

    // parse_runtime + check_runtime_for_kind: the one call the server route,
    // the client merge and the host's config parser make.
    [[nodiscard]] std::expected<RuntimeSettings, std::string> parse_runtime(const nlohmann::json& value, ServerKind kind);

    // Only the keys that are set, in canonical order; round-trips through
    // parse_runtime.
    [[nodiscard]] nlohmann::json to_json(const RuntimeSettings& settings);

    // `patch` wins key by key; a key absent from `patch` keeps `base`'s value.
    [[nodiscard]] RuntimeSettings merge(const RuntimeSettings& base, const RuntimeSettings& patch);

    // Does moving a running server from `old_settings` to `new_settings` need
    // a restart? llama_server: any difference. Ollama: the sampling keys
    // (temperature, topP, topK, minP, repeatPenalty, numPredict) are Modelfile
    // defaults of the derived model and never restart; every other key
    // (gpuLayers, threads, kvCacheType, flashAttention, keepAlive) does.
    [[nodiscard]] bool restart_required(ServerKind kind, const RuntimeSettings& old_settings, const RuntimeSettings& new_settings);

    // ---- rendering (driven by the one table in Runtime.cpp) ---------------

    // llama-server arguments, in canonical key order ("auto" and an off
    // flashAttention emit nothing).
    [[nodiscard]] std::vector<std::string> llama_server_runtime_args(const RuntimeSettings& settings);

    // Ollama server environment (OLLAMA_FLASH_ATTENTION, OLLAMA_KV_CACHE_TYPE,
    // OLLAMA_KEEP_ALIVE).
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> ollama_runtime_env(const RuntimeSettings& settings);

    // Ollama Modelfile PARAMETER lines as (name, value), e.g. ("top_p","0.95").
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> ollama_modelfile_parameters(const RuntimeSettings& settings);

    // One entry of the status file's runtime.applied: how the key reaches this
    // kind of server. `effective` (what the running server reports) is read
    // elsewhere; this layer only knows the channel.
    struct AppliedKnob
    {
        std::string key;   // the JSON key ("topP")
        std::string via;   // flag | env | modelfile | unsupported
        std::string value; // JSON text of the configured value
    };
    [[nodiscard]] std::vector<AppliedKnob> applied_knobs(ServerKind kind, const RuntimeSettings& settings);
} // namespace kaarne::ModelHost
