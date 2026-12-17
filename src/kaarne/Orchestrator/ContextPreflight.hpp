// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The context
// preflight: before a session is spawned on a LOCAL endpoint, compare the
// launch payload (LaunchPayload.hpp) with the endpoint's effective
// context and refuse, warn or pass, with numbers. Policy:
// refuse when the payload does not fit; warn when the
// headroom is under 25%; a per-launch override launches anyway.
//
// Pure and I/O-free, like LaunchPayload: the caller probes the endpoint
// (Mcp/LaunchPreflight.cpp, with dispatch_mutex_ released) and hands the
// facts in; this module only classifies, selects the effective context,
// applies the bands and writes the message. That keeps every decision
// unit-testable without a network.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    // Warn when (context - payload) / context is below this.
    inline constexpr double kPreflightWarnHeadroom = 0.25;
    // The smallest context a refusal/warning ever recommends -- the same
    // threshold the probe calls "recommended" (ApiRoutes.cpp probe route).
    inline constexpr std::int64_t kPreflightRecommendedFloorTokens = 32768;

    // The fields of an endpoint row the preflight reads (Storage-free copy).
    struct PreflightEndpoint
    {
        std::string endpoint_id;
        std::string label;
        std::string base_url;
        std::string server_kind = "generic"; // ollama | llama_server | generic
        std::vector<std::string> protocols;
        std::optional<std::int64_t> context_tokens; // admin-configured; nullopt = unknown
        bool allow_remote = false;
    };

    // Which check applies to an endpoint.
    enum class PreflightKind
    {
        Skipped,     // cloud / ambient: no check at all
        Ollama,      // network probe: /api/tags, /api/ps, /api/show
        LlamaServer, // network probe: /health, /props, /v1/models
        Generic,     // local but no discovery API: endpoint.context_tokens or unknown, NO network
    };
    [[nodiscard]] std::string_view preflight_kind_name(PreflightKind kind);

    struct PreflightClassification
    {
        PreflightKind kind = PreflightKind::Skipped;
        std::string reason; // why (skips especially)
    };
    // base_url empty -> Skipped (ambient). server_kind ollama / llama_server ->
    // probed. generic -> Generic when the host is loopback OR the admin set a
    // context_tokens; otherwise Skipped (a remote/cloud gateway).
    [[nodiscard]] PreflightClassification classify_preflight_endpoint(const PreflightEndpoint& endpoint);

    // What a network probe found. Every optional left empty = not answered.
    struct PreflightProbeFacts
    {
        bool reachable = false; // the server's listing/health call answered
        std::string error;      // when !reachable: the failure text
        // The model listing; nullopt = the listing itself could not be read
        // (reachable server, unusable answer).
        std::optional<std::vector<std::string>> models;
        // Ollama: the model's context when it is LOADED (/api/ps), and a
        // Modelfile-pinned num_ctx (/api/show parameters).
        std::optional<std::int64_t> loaded_context;
        std::optional<std::int64_t> modelfile_num_ctx;
        // llama-server: /props default_generation_settings.n_ctx (per slot)
        // and total_slots; loading = /health answered 503 "Loading model".
        std::optional<std::int64_t> slot_context;
        int total_slots = 1;
        bool loading = false;
        // Non-fatal introspection failures (ps/show/props failing), for the
        // record; never turned into a pass.
        std::vector<std::string> notes;
        // True when the payload was counted by the server's own tokenizer.
        bool payload_counted_by_server = false;
    };

    struct EffectiveContext
    {
        std::optional<std::int64_t> tokens;
        // loaded | modelfile | props | configured | unknown
        std::string source = "unknown";
    };
    [[nodiscard]] EffectiveContext select_effective_context(
        PreflightKind kind, const PreflightEndpoint& endpoint, const std::optional<PreflightProbeFacts>& facts);

    // `model` is in `listing`: exact, or a bare name matching "<name>:latest"
    // (Ollama's implicit tag), either direction.
    [[nodiscard]] bool model_in_listing(std::string_view model, const std::vector<std::string>& listing);

    // The smallest power of two >= payload / (1 - kPreflightWarnHeadroom),
    // never below kPreflightRecommendedFloorTokens.
    [[nodiscard]] std::int64_t recommended_context_tokens(std::size_t payload_tokens);

    // "24 100" -- thousands grouped with a space, as in the task's example.
    [[nodiscard]] std::string group_thousands(std::int64_t value);

    enum class PreflightVerdict
    {
        Skipped,
        Pass,
        Warn,
        Refuse,
    };
    [[nodiscard]] std::string_view preflight_verdict_name(PreflightVerdict verdict);

    struct PreflightInput
    {
        PreflightEndpoint endpoint;
        std::string model;         // the model the session will ask for ("" = the harness default)
        std::size_t payload_tokens = 0; // Estimate (or server-counted)
        // resume only: the session's recorded context (usage_context_tokens);
        // --resume replays the history, so the payload is at least this.
        std::optional<std::int64_t> recorded_context_tokens;
        bool override_requested = false;
    };

    struct PreflightResult
    {
        PreflightVerdict verdict = PreflightVerdict::Skipped;
        PreflightKind kind = PreflightKind::Skipped;
        // fits | low_headroom | does_not_fit | unknown_context | unreachable |
        // model_missing | no_model | skipped
        std::string reason;
        // true = the launch may proceed (pass, warn, skipped, or an
        // overridden context refusal); false = refuse before spawn.
        bool launch_allowed = true;
        bool override_requested = false;
        bool overridden = false; // a refusal the override let through
        std::string endpoint_id;
        std::string endpoint_label;
        std::string model;
        std::size_t payload_tokens = 0;          // the figure compared (max of estimate and recorded)
        std::size_t payload_estimate_tokens = 0; // the estimate alone
        std::optional<std::int64_t> recorded_context_tokens;
        bool payload_counted_by_server = false;
        std::optional<std::int64_t> context_tokens;
        std::string context_source = "unknown";
        std::optional<double> headroom; // (context - payload) / context
        std::optional<std::int64_t> recommended_context;
        std::string message; // one line, numbers included
        std::string remedy;  // the kind's remedy text ("" when none applies)
        std::vector<std::string> notes;
    };

    // The decision. `facts` is required for Ollama/LlamaServer (nullopt there
    // = not probed = refused, fail closed) and ignored otherwise.
    [[nodiscard]] PreflightResult decide_context_preflight(
        const PreflightInput& input, const PreflightClassification& classification, const std::optional<PreflightProbeFacts>& facts);

    // The result as a JSON object string (launch response / transcript line).
    [[nodiscard]] std::string context_preflight_json(const PreflightResult& result);

    // One server.log line (no newline).
    [[nodiscard]] std::string context_preflight_log_line(const PreflightResult& result, std::string_view where);
} // namespace kaarne::Orchestrator
