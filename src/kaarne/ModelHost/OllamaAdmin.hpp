// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The model host's
// post-ready step.
//
// OLLAMA. Once a managed Ollama with a runtime{} block is ready, the host
// keeps a DERIVED model "<model>-kaarne" whose parameters are the entry's
// sampling/offload knobs plus num_ctx = contextTokens:
//
//   POST /api/create {"model": "<model>-kaarne", "from": "<model>",
//                     "parameters": {num_ctx, temperature, top_p, top_k,
//                                    min_p, repeat_penalty, num_predict,
//                                    num_gpu, num_thread}}
//
// (the JSON form of Ollama >= 0.5; only the keys that are set; "auto" emits
// nothing). The streamed NDJSON status lines are consumed under a byte, line
// and wall-clock cap and must end in {"status":"success"}; a streamed
// {"error": ...} line or an HTTP error fails the step. An HTTP 400 to the JSON
// form is retried ONCE with the Modelfile text form ({"model", "modelfile":
// render_modelfile(...) + PARAMETER num_ctx}) -- the fallback for a server
// that does not take `parameters` (10.1: not determined for the installed
// version). Idempotent: /api/show of the base and of the derived model are
// read first, and the model is re-created only when the derived model's
// parameters differ from the base's overlaid by the rendered ones (a knob
// REMOVED from runtime{} is a difference too). /api/show of the derived model
// afterwards is the effective read-back. A derived model is a manifest plus a
// small params layer: no second copy of the weights.
//
// ONE NAME. The derived model is "<model>-kaarne" and only that name is
// looked up: when it is absent the step creates it ON DEMAND. A model under
// any other name is never read, re-created, renamed or deleted by this code.
//
// LLAMA-SERVER. Flags are applied at start. The step reads GET /props
// default_generation_settings.params (temperature, top_p, top_k, min_p,
// repeat_penalty, n_predict) as `effective` where the server reports them;
// absent = null ("as set"). gpuLayers / threads stay "as set".
//
// NEVER LOGGED. The api key (llama-server) is sent as the bearer token only;
// every error text is passed through redact_secret before it leaves this
// file, and nothing here writes a log or a file.
//
// BOUNDED. Every call has a connect and a read timeout; the create stream has
// a total deadline. ModelHostProcess runs the hook on a worker thread, never
// its owner tick, and backs a
// failure off (ModelHostProcess.hpp, PostReadyHook) -- this layer never
// retries on its own, apart from the one form fallback above.
//
// CANCELLABLE. Every call takes a stop token (PostReadyContext::stop
// for the hook): requested before a call, the call is not made; requested
// during one, the call returns at once with "cancelled" -- the request runs
// on an I/O thread of its own that owns copies of what it reads, and is
// left to end on its own timeouts above (httplib cannot interrupt a blocked
// read on Windows: Client::stop() does not wake WSAPoll). A
// default token never stops: the request runs on the caller's thread.

#include "kaarne/ModelHost/ModelHostProcess.hpp"
#include "kaarne/ModelHost/Runtime.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <expected>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace kaarne::ModelHost
{
    inline constexpr std::string_view kDerivedModelSuffix = "-kaarne";

    // "<model>-kaarne" (the literal suffix; "qwen3:8b" -> "qwen3:8b-kaarne").
    [[nodiscard]] std::string derived_model_name(std::string_view model);

    struct AdminLimits
    {
        std::chrono::milliseconds connect_timeout{2000};
        std::chrono::milliseconds read_timeout{30000};
        std::chrono::milliseconds create_deadline{60000}; // the whole /api/create stream
        std::size_t max_body_bytes = 1024 * 1024;          // any one response
        std::size_t max_status_lines = 4096;               // /api/create stream lines
    };

    // Ollama Modelfile parameter name -> value, the nine names this step
    // renders only (num_ctx, temperature, top_p, top_k, min_p, repeat_penalty,
    // num_predict, num_gpu, num_thread); every other parameter (stop, ...) is
    // not ours and is left out.
    using OllamaParameters = std::map<std::string, double>;

    // Pure. The /api/create `parameters` object: num_ctx plus the set
    // Modelfile-carried runtime keys (integers stay integers).
    [[nodiscard]] nlohmann::json render_create_parameters(int num_ctx, const RuntimeSettings& runtime);

    // Pure. The Modelfile text form (fallback): render_modelfile plus
    // "PARAMETER num_ctx <n>".
    [[nodiscard]] std::expected<std::string, std::string> render_create_modelfile(std::string_view model, int num_ctx, const RuntimeSettings& runtime);

    // Pure, STRICT. /api/show's `parameters` text ("name<spaces>value" per
    // line). A line of one of the nine names without a value, with a value
    // that is not a finite number, or the same name twice is an error naming
    // the line; lines of other names are skipped.
    [[nodiscard]] std::expected<OllamaParameters, std::string> parse_show_parameters(std::string_view text);

    // Same key set, every value equal within 1e-6 (relative).
    [[nodiscard]] bool same_parameters(const OllamaParameters& a, const OllamaParameters& b);

    // What the derived model must carry: `base` (the nine names only) with
    // `rendered` (render_create_parameters) on top.
    [[nodiscard]] OllamaParameters expected_derived_parameters(const OllamaParameters& base, const nlohmann::json& rendered);

    // POST /api/show {"model": name}. nullopt = no such model (HTTP 404); an
    // error otherwise names the call and the status.
    [[nodiscard]] std::expected<std::optional<OllamaParameters>, std::string> show(
        const std::string& base_url, const std::string& name, const AdminLimits& limits = {}, std::stop_token stop = {});

    // POST /api/create as described above (JSON form, Modelfile text on a
    // 400). Success = the stream ended in status "success".
    [[nodiscard]] std::expected<void, std::string> create_derived(const std::string& base_url, const std::string& model, int num_ctx,
        const RuntimeSettings& runtime, const AdminLimits& limits = {}, std::stop_token stop = {});

    // The runtime keys an Ollama /api/show read-back can fill, from the
    // derived model's parameters (JSON text per key).
    [[nodiscard]] std::map<std::string, std::string> ollama_effective(const RuntimeSettings& runtime, const OllamaParameters& derived);

    // Pure. From a /props JSON document: default_generation_settings.params
    // values for the set runtime keys llama-server reports; a missing block,
    // a missing key or a non-number value leaves the key out (null).
    [[nodiscard]] std::map<std::string, std::string> llama_effective_from_props(const nlohmann::json& props, const RuntimeSettings& runtime);

    // The whole step for one ready server (see the file comment); cancelled through context.stop.
    [[nodiscard]] PostReadyResult ensure_ollama_derived_model(const PostReadyContext& context, const AdminLimits& limits = {});
    [[nodiscard]] PostReadyResult read_llama_generation_settings(const PostReadyContext& context, const AdminLimits& limits = {});

    // HostOptions::post_ready for production: an entry without a runtime
    // block runs nothing (today's behaviour); ollama -> the derived model,
    // llama_server -> the /props read-back.
    [[nodiscard]] PostReadyHook make_post_ready_hook(AdminLimits limits = {});
} // namespace kaarne::ModelHost
