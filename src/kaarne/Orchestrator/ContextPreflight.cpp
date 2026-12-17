// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/ContextPreflight.hpp"

#include "kaarne/Net.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>

namespace kaarne::Orchestrator
{
    std::string_view preflight_kind_name(PreflightKind kind)
    {
        switch (kind)
        {
        case PreflightKind::Ollama:
            return "ollama";
        case PreflightKind::LlamaServer:
            return "llama_server";
        case PreflightKind::Generic:
            return "generic";
        case PreflightKind::Skipped:
            break;
        }
        return "skipped";
    }

    std::string_view preflight_verdict_name(PreflightVerdict verdict)
    {
        switch (verdict)
        {
        case PreflightVerdict::Pass:
            return "pass";
        case PreflightVerdict::Warn:
            return "warn";
        case PreflightVerdict::Refuse:
            return "refuse";
        case PreflightVerdict::Skipped:
            break;
        }
        return "skipped";
    }

    PreflightClassification classify_preflight_endpoint(const PreflightEndpoint& endpoint)
    {
        if (endpoint.base_url.empty())
        {
            // The ambient subscription target (no network endpoint of its own)
            // -- the harness's own cloud account, nothing local to measure.
            return {PreflightKind::Skipped, "no base_url: ambient/cloud endpoint"};
        }
        if (endpoint.server_kind == "ollama")
        {
            return {PreflightKind::Ollama, "server_kind ollama"};
        }
        if (endpoint.server_kind == "llama_server")
        {
            return {PreflightKind::LlamaServer, "server_kind llama_server"};
        }
        // generic: no discovery API to dial (task body: "generic ->
        // endpoint.context_tokens or 'unknown'"), so never a network probe --
        // which also keeps every pre-v94 generic+ollama-native row (all
        // migrated Ollama rows) un-dialed until an admin sets its kind.
        const bool loopback = kaarne::is_loopback_address(kaarne::extract_host_from_base_url(endpoint.base_url));
        if (loopback)
        {
            return {PreflightKind::Generic, "generic endpoint on a loopback host"};
        }
        if (endpoint.context_tokens)
        {
            return {PreflightKind::Generic, "generic endpoint with an admin-configured context"};
        }
        return {PreflightKind::Skipped, "generic endpoint on a non-loopback host with no configured context: treated as cloud"};
    }

    EffectiveContext select_effective_context(
        PreflightKind kind, const PreflightEndpoint& endpoint, const std::optional<PreflightProbeFacts>& facts)
    {
        if (kind == PreflightKind::Ollama && facts)
        {
            if (facts->loaded_context)
            {
                return {facts->loaded_context, "loaded"};
            }
            if (facts->modelfile_num_ctx)
            {
                return {facts->modelfile_num_ctx, "modelfile"};
            }
        }
        if (kind == PreflightKind::LlamaServer && facts && facts->slot_context)
        {
            return {facts->slot_context, "props"};
        }
        if (kind != PreflightKind::Skipped && endpoint.context_tokens)
        {
            return {endpoint.context_tokens, "configured"};
        }
        return {};
    }

    bool model_in_listing(std::string_view model, const std::vector<std::string>& listing)
    {
        constexpr std::string_view latest = ":latest";
        for (const auto& entry : listing)
        {
            if (entry == model)
            {
                return true;
            }
            if (model.find(':') == std::string_view::npos && entry.size() == model.size() + latest.size()
                && std::string_view(entry).substr(0, model.size()) == model && std::string_view(entry).substr(model.size()) == latest)
            {
                return true;
            }
            if (entry.find(':') == std::string::npos && model.size() == entry.size() + latest.size()
                && model.substr(0, entry.size()) == entry && model.substr(entry.size()) == latest)
            {
                return true;
            }
        }
        return false;
    }

    std::int64_t recommended_context_tokens(std::size_t payload_tokens)
    {
        const double needed = static_cast<double>(payload_tokens) / (1.0 - kPreflightWarnHeadroom);
        std::int64_t recommended = kPreflightRecommendedFloorTokens;
        while (static_cast<double>(recommended) < needed)
        {
            recommended *= 2;
        }
        return recommended;
    }

    std::string group_thousands(std::int64_t value)
    {
        const bool negative = value < 0;
        std::string digits = std::to_string(negative ? -value : value);
        std::string out;
        for (std::size_t i = 0; i < digits.size(); ++i)
        {
            if (i != 0 && (digits.size() - i) % 3 == 0)
            {
                out += ' ';
            }
            out += digits[i];
        }
        return negative ? "-" + out : out;
    }

    namespace
    {
        std::string remedy_for(PreflightKind kind, std::int64_t recommended)
        {
            const std::string target = group_thousands(recommended);
            switch (kind)
            {
            case PreflightKind::Ollama:
                return "raise OLLAMA_CONTEXT_LENGTH to >= " + target +
                       " in the Ollama server's environment and restart it (or pin `PARAMETER num_ctx " +
                       std::to_string(recommended) + "` in a Modelfile and `ollama create` it), or launch with the small-model profile";
            case PreflightKind::LlamaServer:
                return "restart llama-server with a per-slot context >= " + target +
                       " (--ctx-size is split across --parallel slots: raise --ctx-size or lower --parallel), or launch with the "
                       "small-model profile";
            case PreflightKind::Generic:
                return "raise the server's context window to >= " + target +
                       " (see its documentation) and set this endpoint's context to match, or launch with the small-model profile";
            case PreflightKind::Skipped:
                break;
            }
            return {};
        }

        std::string context_source_text(const std::string& source)
        {
            if (source == "loaded")
            {
                return "loaded";
            }
            if (source == "modelfile")
            {
                return "pinned by Modelfile num_ctx";
            }
            if (source == "props")
            {
                return "per slot, /props";
            }
            if (source == "configured")
            {
                return "configured on the endpoint";
            }
            return source;
        }

        std::string endpoint_phrase(const PreflightInput& input)
        {
            std::string out = "endpoint \"" + (input.endpoint.label.empty() ? input.endpoint.endpoint_id : input.endpoint.label) + "\"";
            if (!input.model.empty())
            {
                out += " (model " + input.model + ")";
            }
            return out;
        }

        std::string listing_text(const std::vector<std::string>& listing)
        {
            if (listing.empty())
            {
                return "none";
            }
            constexpr std::size_t kMaxNamed = 12;
            std::string out;
            for (std::size_t i = 0; i < listing.size() && i < kMaxNamed; ++i)
            {
                out += (i == 0 ? "" : ", ") + listing[i];
            }
            if (listing.size() > kMaxNamed)
            {
                out += ", ... (" + std::to_string(listing.size()) + " total)";
            }
            return out;
        }
    } // namespace

    PreflightResult decide_context_preflight(
        const PreflightInput& input, const PreflightClassification& classification, const std::optional<PreflightProbeFacts>& facts)
    {
        PreflightResult result;
        result.kind = classification.kind;
        result.endpoint_id = input.endpoint.endpoint_id;
        result.endpoint_label = input.endpoint.label;
        result.model = input.model;
        result.override_requested = input.override_requested;
        result.payload_estimate_tokens = input.payload_tokens;
        result.recorded_context_tokens = input.recorded_context_tokens;
        result.payload_tokens = input.payload_tokens;
        if (input.recorded_context_tokens && *input.recorded_context_tokens > 0
            && static_cast<std::size_t>(*input.recorded_context_tokens) > result.payload_tokens)
        {
            result.payload_tokens = static_cast<std::size_t>(*input.recorded_context_tokens);
        }

        if (classification.kind == PreflightKind::Skipped)
        {
            result.verdict = PreflightVerdict::Skipped;
            result.reason = "skipped";
            result.launch_allowed = true;
            result.message = "context preflight skipped: " + classification.reason;
            return result;
        }

        const std::string where = endpoint_phrase(input);
        const auto refuse = [&](std::string reason, std::string message) {
            result.verdict = PreflightVerdict::Refuse;
            result.reason = std::move(reason);
            result.launch_allowed = false;
            result.message = std::move(message);
            return result;
        };

        // Fail closed on a probed kind: no facts, or the server did not answer.
        const bool probed_kind = classification.kind == PreflightKind::Ollama || classification.kind == PreflightKind::LlamaServer;
        if (probed_kind)
        {
            if (!facts || !facts->reachable)
            {
                return refuse("unreachable",
                    "context preflight refused: " + where + " is not reachable" +
                        (facts && !facts->error.empty() ? " (" + facts->error + ")" : std::string()) +
                        " - start the server or fix the endpoint's base_url; the session is never sent anywhere else");
            }
            result.notes = facts->notes;
            result.payload_counted_by_server = facts->payload_counted_by_server;
            if (classification.kind == PreflightKind::Ollama && input.model.empty())
            {
                return refuse("no_model",
                    "context preflight refused: no model chosen for " + where +
                        " - an Ollama endpoint only serves pulled models; available: " +
                        listing_text(facts->models.value_or(std::vector<std::string>{})));
            }
            if (!input.model.empty() && facts->models && !facts->models->empty() && !model_in_listing(input.model, *facts->models))
            {
                return refuse("model_missing",
                    "context preflight refused: model \"" + input.model + "\" is not served by " + where +
                        "; available: " + listing_text(*facts->models));
            }
            if (!input.model.empty() && !facts->models)
            {
                result.notes.push_back("the model listing could not be read; model presence not verified");
            }
        }

        const auto context = select_effective_context(classification.kind, input.endpoint, facts);
        result.context_source = context.source;
        result.context_tokens = context.tokens;
        const std::int64_t recommended = recommended_context_tokens(result.payload_tokens);
        const std::string payload_text = "payload ~ " + group_thousands(static_cast<std::int64_t>(result.payload_tokens)) + " tokens" +
                                         (result.payload_tokens != result.payload_estimate_tokens ? " (recorded session context)" : "");

        if (!context.tokens || *context.tokens <= 0)
        {
            // Unknown never passes silently (task body).
            result.verdict = PreflightVerdict::Warn;
            result.reason = "unknown_context";
            result.launch_allowed = true;
            result.recommended_context = recommended;
            result.remedy = remedy_for(classification.kind, recommended);
            std::string why;
            if (classification.kind == PreflightKind::Ollama)
            {
                why = "the model is not loaded and pins no num_ctx, so the server default (OLLAMA_CONTEXT_LENGTH) applies and is not readable";
            }
            else if (classification.kind == PreflightKind::LlamaServer)
            {
                why = facts && facts->loading ? "llama-server is still loading its model (/props not available yet)"
                                              : "llama-server did not report /props";
            }
            else
            {
                why = "a generic server does not report one and this endpoint has no configured context";
            }
            result.message = "context preflight warning: " + payload_text + ", endpoint context unknown on " + where + " (" + why +
                             ") - make sure it is >= " + group_thousands(recommended) + " tokens";
            return result;
        }

        const std::int64_t ctx = *context.tokens;
        const auto payload = static_cast<std::int64_t>(result.payload_tokens);
        result.headroom = static_cast<double>(ctx - payload) / static_cast<double>(ctx);
        const std::string numbers = payload_text + ", endpoint context " + group_thousands(ctx) + " (" +
                                    context_source_text(context.source) + ") on " + where;
        if (payload > ctx)
        {
            result.recommended_context = recommended;
            result.remedy = remedy_for(classification.kind, recommended);
            if (input.override_requested)
            {
                result.verdict = PreflightVerdict::Refuse;
                result.reason = "does_not_fit";
                result.launch_allowed = true;
                result.overridden = true;
                result.message = "context preflight OVERRIDDEN: " + numbers +
                                 " - the payload does not fit; launched anyway on the caller's override (expect a truncated prompt)";
                return result;
            }
            return refuse("does_not_fit", "context preflight refused: " + numbers + " - " + result.remedy +
                                              " (pass contextPreflightOverride: true to launch anyway)");
        }
        if (*result.headroom < kPreflightWarnHeadroom)
        {
            result.verdict = PreflightVerdict::Warn;
            result.reason = "low_headroom";
            result.launch_allowed = true;
            result.recommended_context = recommended;
            result.remedy = remedy_for(classification.kind, recommended);
            const auto percent = static_cast<long long>(std::floor(*result.headroom * 100.0));
            result.message = "context preflight warning: " + numbers + " - only " + std::to_string(percent) +
                             "% headroom left for the conversation; " + result.remedy;
            return result;
        }
        result.verdict = PreflightVerdict::Pass;
        result.reason = "fits";
        result.launch_allowed = true;
        const auto percent = static_cast<long long>(std::floor(*result.headroom * 100.0));
        result.message = "context preflight ok: " + numbers + " (" + std::to_string(percent) + "% headroom)";
        return result;
    }

    std::string context_preflight_json(const PreflightResult& result)
    {
        nlohmann::json out{
            {"verdict", std::string(preflight_verdict_name(result.verdict))},
            {"kind", std::string(preflight_kind_name(result.kind))},
            {"reason", result.reason},
            {"launchAllowed", result.launch_allowed},
            {"overrideRequested", result.override_requested},
            {"overridden", result.overridden},
            {"endpointId", result.endpoint_id},
            {"endpointLabel", result.endpoint_label},
            {"model", result.model},
            {"payloadTokens", result.payload_tokens},
            {"payloadEstimateTokens", result.payload_estimate_tokens},
            {"recordedContextTokens",
             result.recorded_context_tokens ? nlohmann::json(*result.recorded_context_tokens) : nlohmann::json(nullptr)},
            {"payloadCountedByServer", result.payload_counted_by_server},
            {"contextTokens", result.context_tokens ? nlohmann::json(*result.context_tokens) : nlohmann::json(nullptr)},
            {"contextSource", result.context_source},
            {"headroom", result.headroom ? nlohmann::json(*result.headroom) : nlohmann::json(nullptr)},
            {"warnHeadroom", kPreflightWarnHeadroom},
            {"recommendedContextTokens", result.recommended_context ? nlohmann::json(*result.recommended_context) : nlohmann::json(nullptr)},
            {"message", result.message},
            {"remedy", result.remedy},
        };
        if (!result.notes.empty())
        {
            out["notes"] = result.notes;
        }
        return out.dump();
    }

    std::string context_preflight_log_line(const PreflightResult& result, std::string_view where)
    {
        std::string line = "context-preflight where=" + std::string(where) + " verdict=" + std::string(preflight_verdict_name(result.verdict)) +
                           " reason=" + result.reason + " kind=" + std::string(preflight_kind_name(result.kind)) +
                           " endpoint=" + result.endpoint_id + " model=" + (result.model.empty() ? "-" : result.model) +
                           " payload=" + std::to_string(result.payload_tokens) + " context=" +
                           (result.context_tokens ? std::to_string(*result.context_tokens) : std::string("unknown")) +
                           " source=" + result.context_source + " launch=" + (result.launch_allowed ? "allowed" : "refused");
        if (result.override_requested)
        {
            line += result.overridden ? " override=used" : " override=requested";
        }
        line += " message=\"" + result.message + "\"";
        return line;
    }
} // namespace kaarne::Orchestrator
