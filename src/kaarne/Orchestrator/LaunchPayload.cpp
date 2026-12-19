// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/LaunchPayload.hpp"

#include "kaarne/ClaudeMdSection.hpp"
#include "kaarne/Orchestrator/HarnessRegistry.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <set>

namespace kaarne::Orchestrator
{
    TokenEstimator::Estimate TokenEstimator::estimate(std::string_view text) const
    {
        if (text.empty())
        {
            return {};
        }
        if (counter)
        {
            if (auto exact = counter(text))
            {
                return {*exact, true};
            }
        }
        const double ratio = bytes_per_token > 0.0 ? bytes_per_token : kDefaultBytesPerToken;
        return {static_cast<std::size_t>(std::ceil(static_cast<double>(text.size()) / ratio)), false};
    }

    HarnessConstant harness_context_constant(std::string_view harness_key)
    {
        const auto normalized = normalize_harness_key(harness_key);
        const std::string key = normalized ? std::string(*normalized) : std::string(harness_key);
        if (key == "claude_code")
        {
            return {key, 10000,
                    "ASSUMPTION, not measured directly. A first-turn measurement (2026-08-28) found ~22-33k tokens before the "
                    "first user word; minus its Kaarne tool definitions (~9-10k), CLAUDE.md+AGENTS.md (~4.2k) and the "
                    "digest (~1k) leaves ~7-18k for Claude Code's own system prompt and ~15 built-in tools. 10000 is "
                    "taken; replace with a measured first-turn usage figure when one exists."};
        }
        if (key == "codex")
        {
            return {key, 6000,
                    "ASSUMPTION, not measured. No measurement of Codex's base instructions plus its shell/apply_patch/"
                    "plan tools exists on this repo; 6000 is an order-of-magnitude placeholder (smaller than Claude "
                    "Code's, which ships ~15 built-in tool schemas)."};
        }
        return {key, 0, "unknown harness \"" + key + "\": no constant, nothing counted for its own prompt and tools"};
    }

    std::size_t managed_block_bytes(std::string_view content)
    {
        // The first <kaarne> span, the same reader apply_claudemd_section uses (the only spelling
        // read).
        const auto span = find_section_span(content);
        if (!span || !span->closed)
        {
            return 0;
        }
        return span->end - span->begin;
    }

    namespace
    {
        PayloadPart text_part(
            const TokenEstimator& estimator, std::string id, std::string label, const std::string& text, std::string note = {})
        {
            const auto estimate = estimator.estimate(text);
            return PayloadPart{
                .id = std::move(id),
                .label = std::move(label),
                .bytes = text.size(),
                .tokens = estimate.tokens,
                .method = estimate.counted ? "counter" : "ratio",
                .note = std::move(note),
            };
        }
    } // namespace

    LaunchPayload compute_launch_payload(const LaunchPayloadInput& input, const TokenEstimator& estimator)
    {
        LaunchPayload payload;
        payload.bytes_per_token = estimator.bytes_per_token > 0.0 ? estimator.bytes_per_token : kDefaultBytesPerToken;
        payload.endpoint_system_prompt_bytes = input.endpoint_system_prompt.size();
        payload.role_text_bytes = input.role_text.size();
        payload.launch_context_bytes = input.launch_context.size();

        // Endpoint system prompt + role text + launch context, composed by the
        // SAME function the launch path uses, so a change to the composition
        // is measured, not re-implemented here.
        const auto instructions =
            resolve_launch_instructions(input.mode, input.endpoint_system_prompt, input.role_text, input.launch_context);
        const bool append = input.mode == InstructionMode::Append;
        payload.parts.push_back(text_part(
            estimator, "instructions_base", append ? "System prompt (endpoint, append mode)" : "System prompt (launch context + endpoint + role)",
            instructions.base));
        payload.parts.push_back(text_part(
            estimator, "instructions_developer", "Developer instructions (launch context + role)", instructions.developer,
            append ? "" : "empty in replace mode: everything is in the system prompt"));

        // Kaarne tools/list, as served. The allow-list never removes a tool
        // from it (Server::handle_tools_list takes no profile; the allow-list
        // is a per-call refusal in Server::enforce_allowed_tools), so the part
        // is the full list; the filtered figure is what a cut list would cost.
        std::string tools_note;
        if (!input.tools_list_json.empty())
        {
            std::set<std::string, std::less<>> allowed;
            if (input.allowed_tools)
            {
                allowed.insert(input.allowed_tools->begin(), input.allowed_tools->end());
                payload.tools_allowed_count = input.allowed_tools->size();
            }
            const auto parsed = nlohmann::json::parse(input.tools_list_json, nullptr, false);
            if (!parsed.is_discarded() && parsed.contains("tools") && parsed.at("tools").is_array())
            {
                nlohmann::json filtered = nlohmann::json::array();
                for (const auto& tool : parsed.at("tools"))
                {
                    ++payload.tools_total_count;
                    if (!input.allowed_tools || (tool.contains("name") && tool.at("name").is_string() && allowed.contains(tool.at("name").get<std::string>())))
                    {
                        filtered.push_back(tool);
                    }
                }
                const std::string filtered_text = nlohmann::json{{"tools", filtered}}.dump();
                payload.tools_bytes_if_filtered = filtered_text.size();
                payload.tools_tokens_if_filtered = estimator.estimate(filtered_text).tokens;
            }
            else
            {
                tools_note = "tools_list_json is not a {\"tools\":[...]} document; counted as opaque text";
                payload.tools_bytes_if_filtered = input.tools_list_json.size();
                payload.tools_tokens_if_filtered = estimator.estimate(input.tools_list_json).tokens;
            }
            if (tools_note.empty())
            {
                tools_note = std::to_string(payload.tools_total_count) + " tools, full list as served to every profile";
                if (input.allowed_tools)
                {
                    tools_note += "; allow-list of " + std::to_string(input.allowed_tools->size()) +
                                  " does NOT shrink it (per-call refusal only)";
                }
            }
        }
        else
        {
            tools_note = "no tools/list supplied";
        }
        payload.parts.push_back(text_part(estimator, "kaarne_tools", "Kaarne tools/list", input.tools_list_json, tools_note));

        for (const auto& file : input.guidance_files)
        {
            auto part = text_part(
                estimator, "guidance:" + file.name, file.name, file.content, file.exists ? "" : "file not present");
            part.managed_block_bytes = managed_block_bytes(file.content);
            payload.parts.push_back(std::move(part));
        }

        const auto constant = harness_context_constant(input.harness_key);
        payload.parts.push_back(PayloadPart{
            .id = "harness_constant",
            .label = "Harness own prompt and built-in tools (" + constant.harness + ")",
            .bytes = 0,
            .tokens = constant.tokens,
            .method = "assumption",
            .note = constant.source,
        });

        for (const auto& part : payload.parts)
        {
            payload.total_bytes += part.bytes;
            payload.total_tokens += part.tokens;
        }
        return payload;
    }

    std::string launch_payload_json(const LaunchPayload& payload)
    {
        nlohmann::json parts = nlohmann::json::array();
        for (const auto& part : payload.parts)
        {
            parts.push_back({
                {"id", part.id},
                {"label", part.label},
                {"bytes", part.bytes},
                {"tokens", part.tokens},
                {"method", part.method},
                {"note", part.note},
                {"managedBlockBytes", part.managed_block_bytes},
            });
        }
        return nlohmann::json{
            {"parts", parts},
            {"totalBytes", payload.total_bytes},
            {"totalTokens", payload.total_tokens},
            {"bytesPerToken", payload.bytes_per_token},
            {"endpointSystemPromptBytes", payload.endpoint_system_prompt_bytes},
            {"roleTextBytes", payload.role_text_bytes},
            {"launchContextBytes", payload.launch_context_bytes},
            {"tools",
             {
                 {"totalCount", payload.tools_total_count},
                 {"allowedCount", payload.tools_allowed_count ? nlohmann::json(*payload.tools_allowed_count) : nlohmann::json(nullptr)},
                 {"listShrunkByAllowList", payload.tools_list_shrunk_by_allow_list},
                 {"bytesIfFiltered", payload.tools_bytes_if_filtered},
                 {"tokensIfFiltered", payload.tools_tokens_if_filtered},
             }},
        }.dump();
    }
    MacroPartReport report_macro_part(
        std::string_view part, PromptMacros::Channel channel, std::string_view raw, const PromptMacros::MacroContext& ctx)
    {
        MacroPartReport report;
        report.part = std::string(part);
        report.channel = channel == PromptMacros::Channel::system ? "system" : "prompt";
        report.raw_bytes = raw.size();
        report.expanded_bytes = raw.size();
        if (raw.find("{{") == std::string_view::npos)
        {
            return report; // identity: the engine is not even run
        }
        auto expansion = PromptMacros::expand_prompt_macros(raw, ctx, channel);
        report.used = expansion.used;
        report.unavailable = expansion.unavailable;
        report.unknown = expansion.unknown;
        report.malformed = expansion.malformed;
        report.misplaced = expansion.misplaced;
        report.error = expansion.error;
        report.expanded_ok = expansion.ok();
        if (expansion.ok())
        {
            report.expanded_bytes = expansion.text.size();
            for (const auto& name : expansion.used)
            {
                if (!ctx.values.contains(name))
                {
                    report.fell_back.push_back(name);
                }
            }
        }
        return report;
    }

    std::string macro_parts_json(const std::vector<MacroPartReport>& reports)
    {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& r : reports)
        {
            out.push_back({
                {"part", r.part},
                {"channel", r.channel},
                {"rawBytes", r.raw_bytes},
                {"expandedBytes", r.expanded_ok ? nlohmann::json(r.expanded_bytes) : nlohmann::json(nullptr)},
                {"ok", r.expanded_ok},
                {"used", r.used},
                {"unavailable", r.unavailable},
                {"fellBack", r.fell_back},
                {"unknown", r.unknown},
                {"malformed", r.malformed},
                {"misplaced", r.misplaced},
                {"error", r.error.empty() ? nlohmann::json(nullptr) : nlohmann::json(r.error)},
            });
        }
        return out.dump();
    }
} // namespace kaarne::Orchestrator
