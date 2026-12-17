// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <functional>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "kaarne/ModelHost/MarksFolder.hpp"

// The READ-ONLY index of one model store in Ollama's layout:
//
//   <store>/blobs/sha256-<hex>                                   the GGUF bytes (the model layer)
//   <store>/blobs/sha256-<hex>-partial[-N]                       Ollama's in-flight download
//   <store>/manifests/registry.ollama.ai/library/<name>/<tag>    OCI-shaped manifest (library model)
//   <store>/manifests/hf.co/<user>/<repo>/<quant>                `ollama pull hf.co/...`
//   <store>/kaarne/<name>__<tag>.json                            the Kaarne card, Kaarne-owned; the marks
//                                                                folder of MarksFolder.hpp (an older binary's folder under <store>
//                                                                is not read)
//
// index_store() NEVER WRITES: it lists directories and reads manifests, cards and (bounded) GGUF headers. Nothing is
// created, renamed, hashed-and-fixed or deleted -- an invalid card or a broken manifest is REPORTED, not repaired.
//
// The card for a manifest is looked up as `<name>__<tag>.json` in the marks folders, where, for a library model,
// <name>/<tag> are the manifest path's last two components (`library/qwen3/8b` -> `qwen3__8b.json`; the tag `latest` also tries
// `qwen3.json`), and for an hf.co model <name> is the repo and <tag> the quant (`hf.co/u/Repo/Q4_K_M` ->
// `Repo__Q4_K_M.json`).
//
// servesVia is computed from the manifest's layers: exactly ONE model layer (application/vnd.ollama.image.model)
// = one GGUF file = ["ollama", "llama_server"]; several model layers (a split model) = ["ollama"] only. This is the
// documented v1 simplification (llama-server is handed a single file by path), not a statement about speed.
namespace kaarne::ModelHost
{
    inline constexpr std::string_view kOllamaModelMediaType = "application/vnd.ollama.image.model";

    // The Kaarne card. Strict: an unknown key, a wrong type or an out-of-set value is an error
    // naming the key.
    struct StoreCard
    {
        int schema = 1;
        std::string name;
        std::string origin_kind; // ollama-library | hf-repo | url
        std::string origin_ref;
        std::string blob;        // sha256-<64 hex>
        std::int64_t size_bytes = 0;
        std::optional<std::string> quant;
        std::optional<std::int64_t> max_context;
        std::optional<bool> tool_template;
        std::optional<std::string> license;
        std::optional<std::string> added_at;
        std::optional<std::string> added_by;
        std::vector<std::string> runtimes;           // ollama | llama_server
        std::optional<nlohmann::json> defaults_runtime; // defaults.runtime, kept as raw JSON (validated by the runtime task)
    };

    [[nodiscard]] std::expected<StoreCard, std::string> parse_card(std::string_view json_text);

    enum class ModelState
    {
        ready,
        downloading,
        unusable,
        card_invalid,
    };
    [[nodiscard]] const char* to_string(ModelState state); // ready | downloading | unusable | card-invalid

    struct StoreModel
    {
        std::string name;                // the card's name when a valid card is joined, else the key
        std::string ref;                 // the pull/serve key: `qwen3:8b` or `hf.co/<user>/<repo>:<quant>`
        std::string origin_kind;         // ollama-library | hf-repo | url | other
        std::string origin_ref;
        std::string manifest;            // relative to <store>/manifests, '/'-separated
        std::string blob;                // `sha256-<hex>` of the (first) model layer; empty when there is none
        std::string blob_path;           // absolute
        std::int64_t size_bytes = 0;     // the manifest's model layer size(s), summed
        std::int64_t partial_bytes = 0;  // bytes of `-partial` files present for the model layer(s)
        std::optional<std::string> quant;
        std::optional<std::int64_t> max_context;
        std::optional<std::int64_t> layers;        // <arch>.block_count from the header
        std::optional<bool> tool_template;
        std::optional<std::string> license;
        std::vector<std::string> serves_via;
        ModelState state = ModelState::ready;
        std::string detail;              // why the state is not ready (empty when ready)
        bool card_present = false;
        std::string card_error;          // set when a card file exists but did not parse
        std::string header_error;        // set when a field the card did not give could not be read from the header
    };

    struct StoreCardProblem
    {
        std::string file; // the file name, in <store>/kaarne
        std::string error;
    };

    struct StoreIndex
    {
        std::string path;
        std::string error;                              // non-empty: the store could not be read (missing, not a directory)
        std::vector<StoreModel> models;                 // sorted by ref
        std::vector<std::string> unreferenced_partials; // `-partial` blobs no manifest names (a pull with no manifest yet)
        std::vector<StoreCardProblem> orphan_cards;     // card files that join no manifest (valid or not)
        std::int64_t used_bytes = 0;                    // every regular file under the store
        std::int64_t free_bytes = -1;                   // std::filesystem::space(...).available; -1 when unknown
    };

    // Walks `store` and builds the index. Never throws, never writes.
    [[nodiscard]] StoreIndex index_store(const std::filesystem::path& store);

    // camelCase JSON: {path, error, models[], unreferencedPartials[], orphanCards[], usedBytes, freeBytes}.
    [[nodiscard]] nlohmann::json to_json(const StoreModel& model);
    [[nodiscard]] nlohmann::json to_json(const StoreIndex& index);

    // The one seam for "which store" (every reader: serve, rm, the reaper, detect, the device sampler):
    // model-host.json `modelStore` > env KAARNE_MODEL_STORE (non-empty) > config.json `model_store` > nullopt.
    // Pull and managed Ollama read model-host.json only and never call this. Pure over its inputs; a missing or
    // unreadable source (or an empty / wrong-typed key) contributes nothing and falls through. It reads, never writes.
    struct StoreSources
    {
        std::optional<std::string> env_value;     // the KAARNE_MODEL_STORE value, if set
        std::filesystem::path model_host_json;    // <home>/model-host.json (may not exist)
        std::filesystem::path config_json;        // <home>/config.json (may not exist)
    };
    [[nodiscard]] std::optional<std::filesystem::path> resolve_model_store(const StoreSources& sources);

    // What a reader reads for KAARNE_MODEL_STORE: the process environment, or a test's own lookup (empty = unset).
    using StoreEnvLookup = std::function<std::optional<std::string>(const std::string& name)>;
    // The one call every reader makes (serve/rm, detect, the device sampler, the host's reaper): the store in force,
    // resolved now from model-host.json at `model_host_json`, the environment through `env`, and config.json at
    // `config_json`. Same order as resolve_model_store: file > env > config.json.
    [[nodiscard]] std::optional<std::filesystem::path> resolve_model_store_for(
        const std::filesystem::path& model_host_json, const std::filesystem::path& config_json, const StoreEnvLookup& env);
} // namespace kaarne::ModelHost
