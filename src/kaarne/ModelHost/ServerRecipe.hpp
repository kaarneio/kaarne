// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// ServerRecipe: PURE
// functions from the model host's desired state to the command line and
// environment that start the model server with exactly those numbers
// (the context length is fixed by whoever starts the server).
//
//   ollama        `<binary> serve`, env OLLAMA_HOST=<bind>:<port>,
//                 OLLAMA_CONTEXT_LENGTH=<context_tokens> (per request) and
//                 OLLAMA_NUM_PARALLEL=<parallel>. Ollama's API has no
//                 authentication, so a non-empty api_key is REFUSED rather
//                 than silently dropped (fail closed: a caller that asked for a
//                 key must not get an open server believing it is protected).
//                 `model` is not part of the command: Ollama loads models on
//                 demand.
//   llama_server  `<binary> -m <file> | -hf <repo> --ctx-size <context_tokens
//                 x parallel> --parallel <parallel> --host <bind> --port <port>
//                 --jinja`, env LLAMA_API_KEY=<key> when keyed (never `--api-key`
//                 on the command line: argv is readable by any same-user process
//                 listing; llama.cpp tools/server README documents `--api-key`
//                 as "(env: LLAMA_API_KEY)"). --ctx-size is the TOTAL the
//                 server divides across its slots, so each
//                 slot gets context_tokens.
//
// `runtime` (Runtime.hpp)
// adds the per-model knobs -- llama_server: --temp --top-p --top-k --min-p
// --repeat-penalty --n-predict -ngl -t --cache-type-k/-v --flash-attn after the
// base set; ollama: OLLAMA_FLASH_ATTENTION / OLLAMA_KV_CACHE_TYPE /
// OLLAMA_KEEP_ALIVE in the server environment, the sampling and GPU/thread
// knobs as Modelfile PARAMETERs (render_modelfile, the text of the derived
// model that the post-ready step creates and the by-hand card shows). `model_store` becomes
// OLLAMA_MODELS=<store> on an ollama server. All unset = today's recipe,
// byte for byte. Every flag spelling lives in Runtime.cpp's one table.
//
// No OS call, no file system access: the result is a Platform::CommandSpec the
// supervisor hands to AgentProcess::spawn, plus a redacted rendering for logs
// and status. THE API KEY: it is in `command` (the child needs it) and nowhere
// else -- `display_command_line`, `display_env`, every Error message and
// health_base_url never carry it.

#include "kaarne/Error.hpp"
#include "kaarne/ModelHost/Runtime.hpp"
#include "kaarne/Platform/Process.hpp"

#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::ModelHost
{
    enum class ServerKind
    {
        ollama,
        llama_server,
    };

    // "ollama" / "llama_server".
    [[nodiscard]] std::string_view server_kind_name(ServerKind kind);

    // How llama-server is told which model to load. Ignored for ollama.
    enum class ModelSource
    {
        file,    // -m <path to a .gguf>
        hf_repo, // -hf <user>/<repo>[:<quant>] (llama-server downloads it)
    };

    struct DesiredState
    {
        ServerKind kind = ServerKind::llama_server;
        // Executable path or bare name; empty = "ollama" / "llama-server".
        std::string binary;
        std::string model;
        ModelSource model_source = ModelSource::file;
        // Context tokens PER SLOT (per request) -- the number the
        // preflight asks for. Must be > 0.
        int context_tokens = 0;
        // Parallel slots (>= 1).
        int parallel = 1;
        // Address the server listens on. 0.0.0.0 / :: are probed on loopback.
        std::string bind = "127.0.0.1";
        // 1..65535 (0 = unset: refused, the supervisor must know where to
        // probe).
        int port = 0;
        // llama_server only (refused for ollama); empty = no key.
        std::string api_key;
        // R-1: per-model runtime knobs (empty = none, the server's defaults).
        RuntimeSettings runtime;
        // R-1: ollama only -- OLLAMA_MODELS=<model_store>; empty = unset (the
        // server's own default). Ignored for llama_server.
        std::string model_store;
    };

    struct Recipe
    {
        // What AgentProcess::spawn runs (carries the key, if any).
        Platform::CommandSpec command;
        // native_command_line(command) with the key replaced by kRedacted.
        std::string display_command_line;
        // command.env_overrides (LLAMA_API_KEY carries the key; shown redacted).
        std::vector<std::pair<std::string, std::string>> display_env;
        // e.g. "http://127.0.0.1:8080" -- where the health probe connects.
        std::string health_base_url;
    };

    // A llama_server `model` of "store:<name>[:tag]" is resolved against the
    // model store (the host does it; build_recipe refuses it unresolved).
    inline constexpr std::string_view kStoreModelPrefix = "store:";

    inline constexpr std::string_view kRedacted = "[redacted]";

    // The default program name for `kind`.
    [[nodiscard]] std::string_view default_binary(ServerKind kind);

    // The host a client on THIS machine connects to for a server bound to
    // `bind`: a wildcard (empty, 0.0.0.0, ::, [::]) becomes the loopback of
    // the same family; an IPv6 literal is bracketed ("[::1]").
    [[nodiscard]] std::string probe_host_for_bind(std::string_view bind);

    // Validates `desired` and renders it. Errors name the offending field and
    // never echo the key.
    [[nodiscard]] std::expected<Recipe, Error> build_recipe(const DesiredState& desired);

    // The Modelfile text of the derived model: `FROM <model>` and one PARAMETER
    // line per Modelfile-carried runtime key (sampling, gpuLayers -> num_gpu,
    // threads -> num_thread). Pure. A model name with a control character is
    // refused (it would inject Modelfile lines).
    [[nodiscard]] std::expected<std::string, Error> render_modelfile(std::string_view model, const RuntimeSettings& runtime);

    // Every occurrence of `secret` in `text` replaced by kRedacted. An empty
    // secret leaves the text unchanged.
    [[nodiscard]] std::string redact_secret(std::string_view text, std::string_view secret);
} // namespace kaarne::ModelHost
