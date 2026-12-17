// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Providers
{
    // A small, genuinely reusable client for Ollama's own native HTTP API
    // — deliberately NOT an Embedding::Provider itself (that's
    // Embedding::OllamaProvider, a thin adapter around this one). Kept
    // separate so a future non-embedding consumer (e.g. wiki
    // generation, the Orchestrator)
    // can add e.g. a generate()/chat() method here later
    // without dragging in anything embedding-shaped. Only embed() exists
    // today — nothing else has been built or wired up yet.
    //
    // httplib.h is a very large single header; it is included in exactly
    // one translation unit (OllamaClient.cpp), never here — see
    // Embedding/HttpProvider.hpp's own comment on the same third-party
    // include policy.
    // Per-call generation options. Each field maps to a key of
    // Ollama's request-level `options` object; unset fields are not sent.
    struct GenerateOptions
    {
        std::optional<std::int64_t> num_ctx; // context window to load the model with
    };

    // What POST /api/show reports, reduced to what Kaarne needs. Every field
    // is "absent unless the server said so" — a missing or malformed source
    // field leaves the member unset/empty rather than inventing a value.
    struct ModelShow
    {
        // model_info["<general.architecture>.context_length"] — the model's
        // trained maximum, NOT what the server will load it with.
        std::optional<std::int64_t> context_length;
        // `num_ctx` from the Modelfile-style `parameters` text block, if the
        // model pins one (the last such line wins). Unset = server default.
        std::optional<std::int64_t> num_ctx;
        // e.g. "completion", "tools", "embedding", "vision", "thinking".
        std::vector<std::string> capabilities;

        [[nodiscard]] bool has_capability(std::string_view name) const
        {
            return std::find(capabilities.begin(), capabilities.end(), name) != capabilities.end();
        }
    };

    // One entry of GET /api/ps.
    struct LoadedModel
    {
        std::string name; // `name`, falling back to `model`
        std::int64_t size = 0;
        std::int64_t size_vram = 0;
        std::optional<std::int64_t> context_length; // absent on older servers
        std::string expires_at;                     // RFC 3339 text as sent; empty if absent
    };

    class OllamaClient
    {
    public:
        struct Config
        {
            std::string base_url = "http://localhost:11434"; // no trailing slash
            std::string token;                                // empty = no Authorization header sent
            bool allow_remote = false;                        // opt-in required for a non-loopback base_url
        };

        // Rejects a non-loopback base_url unless allow_remote is set —
        // same reasoning
        // HttpProvider::create enforces: a memory engine must not
        // silently ship source code to a third party because a config
        // string had the wrong host in it.
        [[nodiscard]] static std::expected<OllamaClient, Error> create(Config config);

        // Ollama's native batch endpoint: POST /api/embed with
        // {model, input: [...]} -> {model, embeddings: [[float]], ...}.
        // The older /api/embeddings ({model, prompt}
        // -> {embedding: [...]}) is documented by Ollama itself as
        // superseded, so this targets /api/embed instead. Response
        // vectors come back in the SAME order as `texts` — unlike the
        // OpenAI-compatible /v1/embeddings shape, Ollama's native
        // response carries no per-item index to match outputs back to
        // inputs, so array order is the only correlation available.
        [[nodiscard]] std::expected<std::vector<std::vector<float>>, Error> embed(
            std::string_view model, std::span<const std::string_view> texts) const;

        // The generate()/chat() method the class header comment above
        // named as this file's reason for staying separate from anything
        // embedding-shaped.
        // Targets Ollama's native single-turn completion endpoint: POST
        // /api/generate with {model, prompt, system?, stream:false} ->
        // {response, done, ...}. Chosen over /api/chat (Ollama's
        // multi-turn messages-array endpoint) because every auxiliary use
        // case this exists for so far — distilling a memory, summarizing a
        // transcript, drafting a commit message — is genuinely single-turn:
        // one prompt in, one text out, no conversation history to carry
        // between calls. `stream` is always false: Kaarne's own MCP tool
        // responses are non-streaming JSON-RPC results, so buffering the
        // whole reply has no real downside and avoids implementing
        // SSE/NDJSON parsing for a capability that doesn't need it yet.
        // `system`, when non-empty, is sent as Ollama's own `system` field
        // (overrides the model's Modelfile-configured default for this one
        // call); empty omits the field entirely rather than sending an
        // explicit empty override.
        //
        // `options`: per-call model options. Default (every
        // field unset) leaves the request body byte-identical to the
        // pre-options serialization — the `options` key is omitted
        // entirely, not sent as {}.
        [[nodiscard]] std::expected<std::string, Error> generate(
            std::string_view model, std::string_view prompt, std::string_view system = {},
            const GenerateOptions& options = {}) const;

        // GET /api/version -> {version: "0.12.3"}. Returns the version string.
        [[nodiscard]] std::expected<std::string, Error> version() const;

        // POST /api/show {model} -> {parameters?, model_info?, capabilities?, ...}.
        // Read-only (no side effect on the server). See ModelShow for what is
        // extracted and how absent fields are represented.
        [[nodiscard]] std::expected<ModelShow, Error> show(std::string_view model) const;

        // GET /api/ps -> {models: [{name, model, size, size_vram,
        // context_length?, expires_at}, ...]}: the models currently loaded in
        // memory. An empty array is a valid, empty result.
        [[nodiscard]] std::expected<std::vector<LoadedModel>, Error> ps() const;

        // Ollama's own native model
        // listing, GET /api/tags -> {models: [{name, ...}, ...]} — used
        // both as the "is this endpoint alive" health check and to
        // populate the settings page's available-models list, so a probe
        // failure and an empty listing are the same call, not two.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> list_models() const;

    private:
        explicit OllamaClient(Config config);
        Config config_;
    };
} // namespace kaarne::Providers
