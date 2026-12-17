// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace kaarne::Providers
{
    // Which wire shape a capability's provider factory should speak.
    // `Http` targets any OpenAI-compatible
    // /v1/embeddings server (and, for generation, /v1/chat/completions) (Ollama's own compatibility endpoint,
    // llama.cpp's llama-server, or anything else in that ecosystem —
    // Kaarne never couples to "Ollama" specifically via this path);
    // `Ollama` targets Ollama's *native* /api/embed batch endpoint
    // instead, which is a genuinely different request/response shape, not
    // just a different base_url.
    enum class Backend
    {
        Http,
        Ollama,
    };

    // The shared "model/endpoint/token" surface:
    // every AI-backed
    // capability resolves its OWN env-var family down to this one shape,
    // so index/search embeddings (today), wiki generation, and
    // the Orchestrator (both later) all read a config that looks
    // the same regardless of which capability or backend it names. Not
    // itself capability-specific — see EmbeddingConfig below for the one
    // capability that exists today.
    struct EndpointConfig
    {
        Backend backend = Backend::Http;
        std::string base_url;
        std::string model;
        std::string token;         // empty = no Authorization header sent
        bool allow_remote = false; // opt-in required for a non-loopback base_url
    };

    // Embeddings' own resolved config: EndpointConfig plus the one field
    // that's genuinely embedding-specific — a future completion/chat
    // capability (wiki generation, the Orchestrator) has no analogous
    // "vector width" to validate responses against.
    struct EmbeddingConfig
    {
        EndpointConfig endpoint;
        std::size_t dimensions = 0;
    };

    // Reads KAARNE_EMBEDDING_BASE_URL/_MODEL/_DIMENSIONS/_PROVIDER/_TOKEN/
    // _ALLOW_REMOTE — the same four variables embeddings have always read
    // (README's own documented set), plus two more:
    // _PROVIDER selects the Backend (unset/"http"/"openai" -> Http,
    // matching every deployment that predates this option; "ollama" ->
    // Ollama), _TOKEN is the new optional bearer token both provider
    // implementations now forward as an Authorization header.
    //
    // nullopt whenever _BASE_URL/_MODEL/_DIMENSIONS aren't all present, or
    // _DIMENSIONS/_PROVIDER hold a value that doesn't parse — matching
    // Server.cpp's existing fail-soft contract (see load_embedding_provider_from_env's
    // own comment): a bad or absent config means "no embedding provider,"
    // never a startup failure. A present-but-invalid _DIMENSIONS or
    // _PROVIDER value is diagnosed to stderr here, the same place the
    // parsing happens; an absent config (the common "embeddings just
    // aren't configured" case) stays silent.
    [[nodiscard]] std::optional<EmbeddingConfig> resolve_embedding_config_from_env();

    // Generation's own resolved config (local-model auxiliary work —
    // see Providers::OllamaClient::generate). No extra
    // field beyond EndpointConfig: unlike embeddings' `dimensions`, a text
    // completion has no fixed-width output to validate a response against,
    // so this returns EndpointConfig directly rather than wrapping it in a
    // single-field struct that would only exist to mirror EmbeddingConfig's
    // shape.
    //
    // Reads KAARNE_GENERATION_BASE_URL/_MODEL/_PROVIDER/_TOKEN/_ALLOW_REMOTE
    // — its own env-var family, deliberately separate from
    // KAARNE_EMBEDDING_*, so a deployment can point generation at a
    // different host/model than embeddings (the two are genuinely
    // different workloads — e.g. a small fast embedding model alongside a
    // larger generation one). nullopt whenever _BASE_URL/_MODEL aren't
    // both present, matching resolve_embedding_config_from_env's fail-soft
    // contract: a capability that isn't configured is silently absent,
    // never a startup failure.
    //
    // Unlike embeddings, an absent _PROVIDER defaults to Backend::Ollama
    // here, not Backend::Http — generation's original (and still the
    // default) deployment shape is Ollama's native /api/generate, so an
    // unset var keeps meaning that. An explicit "http" or
    // "openai" selects Backend::Http, the OpenAI-compatible
    // POST /v1/chat/completions backend (llama-server, Ollama's compat
    // route, anything else in that ecosystem), and "ollama" is accepted
    // explicitly; any other value is diagnosed to stderr and rejected
    // (nullopt). Both are consumed through
    // Providers::create_generation_provider (GenerationProvider.hpp).
    [[nodiscard]] std::optional<EndpointConfig> resolve_generation_config_from_env();

    // KAARNE_GENERATION_MAX_INPUT_TOKENS: optional upper bound on
    // the estimated input a generation call may send; longer input is trimmed
    // (oldest content first, with a visible "[trimmed N chars]" marker — see
    // GenerationProvider.hpp). Unset, empty, or not a positive integer (the
    // last case diagnosed to stderr) = nullopt = nothing is trimmed.
    [[nodiscard]] std::optional<std::int64_t> resolve_generation_max_input_tokens_from_env();
} // namespace kaarne::Providers
