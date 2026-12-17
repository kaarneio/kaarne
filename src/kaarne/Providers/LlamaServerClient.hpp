// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Providers
{
    // A small client for
    // llama.cpp's own `llama-server` HTTP API — a SEPARATE provider from
    // OllamaClient (different endpoints, different semantics), modelled on it: a create() factory enforcing the same
    // loopback / allow_remote rule, a bearer token forwarded on every request
    // when configured, std::expected<T, Error> results where Error::code is the
    // HTTP status (0 = transport / parse failure).
    //
    // Read-only introspection only: health(), props(), list_models(),
    // tokenize(). There is deliberately NO generation here (generation goes
    // through GenerationProvider).
    //
    // Response shapes encoded here are the DOCUMENTED llama.cpp server shapes
    // (tools/server/README.md, formerly examples/server/README.md); they have
    // NOT been verified against a running llama-server.
    // They must be re-checked against a real server. Wherever a field is
    // version-dependent the parser is defensive and says so at the field.
    //
    // httplib.h is included in the .cpp only (same policy as OllamaClient).
    class LlamaServerClient
    {
    public:
        struct Config
        {
            std::string base_url = "http://localhost:8080"; // llama-server's default port; no trailing slash
            std::string token;                               // empty = no Authorization header sent (llama-server --api-key)
            bool allow_remote = false;                       // opt-in required for a non-loopback base_url
        };

        // GET /health outcome. A reachable server is either serving (Ok) or
        // still loading its model (Loading); an unreachable one is an Error.
        enum class HealthState
        {
            Ok,      // 200 {"status":"ok"}
            Loading, // 503 {"error":{"code":503,"message":"Loading model"}} — up, but not ready yet
        };

        // GET /props, reduced to what context preflight and the provider
        // probe need.
        struct Props
        {
            // default_generation_settings.n_ctx — the context of ONE SLOT, not
            // of the whole server: llama-server divides its --ctx-size by
            // --parallel, so with `-c 32768 -np 4` this reads 8192.
            int n_ctx_per_slot = 0;
            // total_slots (= --parallel). Absent in older builds, in which case
            // it defaults to 1 (a single-slot server) — see total_slots_reported.
            int total_slots = 1;
            bool total_slots_reported = false;
            std::string model_alias; // `model_alias`; empty when the server does not report one
            std::string model_path;  // `model_path`; empty when absent
            std::string build_info;  // `build_info` (e.g. "b6123-abcdef0"); empty when absent
        };

        // Rejects a non-loopback base_url unless allow_remote is set — the
        // same rule OllamaClient::create enforces. An endpoint on a separate
        // device stays possible: it is an explicit opt-in, not a silent one.
        [[nodiscard]] static std::expected<LlamaServerClient, Error> create(Config config);

        // GET /health. 200 -> Ok; 503 -> Loading; any other status, a
        // transport failure (server down) or an unparsable 200 body -> Error.
        [[nodiscard]] std::expected<HealthState, Error> health() const;

        // GET /props. `default_generation_settings.n_ctx` is required (an
        // Error without it — a context preflight must not guess); everything
        // else is optional and defaults as documented on Props.
        [[nodiscard]] std::expected<Props, Error> props() const;

        // GET /v1/models -> {"object":"list","data":[{"id":...}]}; returns the
        // ids. Falls back to the Ollama-compat `models[].model|name` array
        // some builds also emit when `data` is absent.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> list_models() const;

        // POST /tokenize {"content": text} -> {"tokens":[...]}; returns the
        // token count (the array's size). Token entries may be ints or
        // {id,piece} objects depending on request flags — only the length is
        // read.
        [[nodiscard]] std::expected<std::size_t, Error> tokenize(std::string_view text) const;

    private:
        explicit LlamaServerClient(Config config);
        Config config_;
    };
} // namespace kaarne::Providers
