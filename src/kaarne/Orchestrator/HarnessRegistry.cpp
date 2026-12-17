// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/HarnessRegistry.hpp"

#include <algorithm>

#include <nlohmann/json.hpp>

namespace kaarne::Orchestrator
{
    std::string_view auth_mode_key(AuthMode mode)
    {
        switch (mode)
        {
        case AuthMode::AmbientSubscription:
            return "ambient-subscription";
        case AuthMode::ByokEndpoint:
            return "byok-endpoint";
        }
        return "";
    }

    std::optional<AuthMode> auth_mode_from_key(std::string_view key)
    {
        if (key == "ambient-subscription")
        {
            return AuthMode::AmbientSubscription;
        }
        if (key == "byok-endpoint")
        {
            return AuthMode::ByokEndpoint;
        }
        return std::nullopt;
    }

    namespace
    {
        // The short, in-code harness list. claude_code is the sole entry
        // today; a second entry (codex, someday) is additive here, never
        // a schema change — see this file's own header comment.
        const std::vector<HarnessInfo>& registry()
        {
            static const std::vector<HarnessInfo> harnesses = {
                HarnessInfo{
                    .key = "claude_code",
                    .display_name = "Claude Code",
                    .auth_modes = {AuthMode::AmbientSubscription, AuthMode::ByokEndpoint},
                    .capabilities = {"protocol_interrupt", "slash_compact", "usage_events", "images", "resume"},
                    .launchable = true,
                    // The PreToolUse guard hooks
                    // (packaging/hooks/kaarne-guard-git.sh/.ps1, provisioned
                    // by Orchestrator/Worktree.cpp into every Claude worktree)
                    // plus the server-side MCP gates; pinned by
                    // tests/guard_git_script_test.cpp on both platforms the
                    // suite runs (the .sh under bash on Windows and Linux).
                    .protection_parity_platforms = {"windows", "linux"},
                },
                // codex is a REAL registry entry whose launch
                // the instance gates (codex_enabled, default off) - never a
                // hard-coded refusal. No byok recipe exists for it
                // (build_recipe returns nullopt), only its own login.
                HarnessInfo{
                    .key = "codex",
                    .display_name = "Codex",
                    .auth_modes = {AuthMode::AmbientSubscription},
                    // usage_events: the adapter already
                    // writes Codex token usage as usage event lines
                    // (thread/tokenUsage/updated), so context_mode=rotate is
                    // launchable; compact still lacks slash_compact.
                    .capabilities = {"delivery_outcomes", "tool_result_receipts", "protocol_interrupt", "usage_events", "resume"},
                    // This build ships the Codex
                    // session adapter (CodexSessionHarness). The instance gate
                    // (codex_enabled, default off) still refuses every launch.
                    .launchable = true,
                },
            };
            return harnesses;
        }

        [[nodiscard]] bool has_protocol(const std::vector<std::string>& protocols, std::string_view protocol)
        {
            return std::find(protocols.begin(), protocols.end(), protocol) != protocols.end();
        }

        // extra_env_json's own long tail: today just a per-tier model
        // alias map (the OpenRouter recipe's own "per-tier model
        // aliases" line) — an object of KEY -> VALUE env var pairs,
        // applied verbatim on top of whatever the recipe itself set.
        // Absent/malformed JSON yields no extra pairs, never a hard
        // failure (same tolerant-parse discipline EndpointStore's own
        // last_probe_models column uses) — the exact alias VALUES a real
        // OpenRouter deployment needs are deployment-specific and were
        // never captured as verified fact anywhere in this codebase, so
        // this reads them from data (an admin's own endpoint config)
        // rather than inventing a guessed default mapping.
        void append_extra_env(std::vector<std::pair<std::string, std::string>>& env_overrides, std::string_view extra_env_json)
        {
            if (extra_env_json.empty())
            {
                return;
            }
            try
            {
                const auto parsed = nlohmann::json::parse(extra_env_json);
                if (!parsed.is_object())
                {
                    return;
                }
                for (const auto& [key, value] : parsed.items())
                {
                    if (value.is_string())
                    {
                        env_overrides.emplace_back(key, value.get<std::string>());
                    }
                }
            }
            catch (const nlohmann::json::exception&)
            {
                // Hand-edited or corrupt extra_env just means "nothing
                // extra" — never a reason to fail the whole spawn.
            }
        }

        [[nodiscard]] bool is_local_server_kind(std::string_view server_kind)
        {
            return server_kind == "ollama" || server_kind == "llama_server";
        }

        // ANTHROPIC_AUTH_TOKEN value for a local server that needs no secret.
        constexpr std::string_view kLocalAuthTokenPlaceholder = "kaarne-local-no-auth";

        // claude_code's own recipes, keyed by AuthMode + (for
        // ByokEndpoint) which protocol actually applies. Priority among
        // an endpoint's advertised protocols when more than one matches
        // (e.g. Ollama, which speaks all three): ollama-native first —
        // Ollama's own Anthropic-compat layer needs the unconditional
        // API-key-clear handling this recipe already codifies
        // regardless of what
        // else it happens to advertise; then openai-chat, the
        // gateway-shaped recipe (OpenRouter's own Ori-harness blog post);
        // then bare anthropic-messages, the plain-API-key recipe — a
        // target with ONLY this protocol is a raw Anthropic-compatible
        // endpoint, not a gateway, so it gets ANTHROPIC_API_KEY directly
        // rather than the AUTH_TOKEN+clear dance the other two need.
        [[nodiscard]] std::optional<HarnessRecipe> claude_code_recipe(const RecipeInput& input)
        {
            if (input.auth_mode == AuthMode::AmbientSubscription)
            {
                // Inherit whatever login already exists on this machine —
                // no endpoint is involved at all, nothing to inject.
                return HarnessRecipe{};
            }

            HarnessRecipe recipe;
            if (is_local_server_kind(input.server_kind)
                && (has_protocol(input.protocols, "ollama-native") || has_protocol(input.protocols, "openai-chat")
                    || has_protocol(input.protocols, "anthropic-messages")))
            {
                // A local inference server (Ollama, llama-server)
                // is driven by its OWN kind-aware recipe, whatever protocol
                // mix it advertises.
                if (!input.base_url.empty())
                {
                    recipe.env_overrides.emplace_back("ANTHROPIC_BASE_URL", input.base_url);
                }
                // Key isolation: a cloud API key never sits next to a local
                // base URL, so ANTHROPIC_API_KEY is cleared unconditionally and
                // the credential (or a placeholder - a local server needs
                // none, claude still wants some auth value) rides AUTH_TOKEN.
                recipe.env_overrides.emplace_back("ANTHROPIC_API_KEY", "");
                recipe.env_overrides.emplace_back(
                    "ANTHROPIC_AUTH_TOKEN", input.secret.empty() ? std::string(kLocalAuthTokenPlaceholder) : input.secret);
                // A local model is no match for claude's full cloud system prompt.
                recipe.env_overrides.emplace_back("CLAUDE_CODE_SIMPLE_SYSTEM_PROMPT", "1");
                // Per-tier model aliases (ANTHROPIC_DEFAULT_{HAIKU,SONNET,OPUS}_MODEL,
                // ANTHROPIC_SMALL_FAST_MODEL, ...) come from extra_env, so
                // background/small-model calls name a model the local server
                // has. A cloud key smuggled in through extra_env is dropped.
                std::vector<std::pair<std::string, std::string>> extra;
                append_extra_env(extra, input.extra_env_json);
                for (auto& pair : extra)
                {
                    if (pair.first != "ANTHROPIC_API_KEY")
                    {
                        recipe.env_overrides.push_back(std::move(pair));
                    }
                }
                return recipe;
            }
            if (has_protocol(input.protocols, "ollama-native"))
            {
                // The recipe: Ollama's own
                // Anthropic-compat layer requires ANTHROPIC_API_KEY=""
                // alongside _BASE_URL/_AUTH_TOKEN, exactly like Claude
                // Code's own real headless OAuth-only mode does — a
                // leftover real key on the spawning process's own
                // ambient env must never leak into a spawn pointed at a
                // custom endpoint (the leak fix, codified here so
                // it is never re-learned by a future recipe).
                if (!input.base_url.empty())
                {
                    recipe.env_overrides.emplace_back("ANTHROPIC_BASE_URL", input.base_url);
                }
                recipe.env_overrides.emplace_back("ANTHROPIC_API_KEY", "");
                if (!input.secret.empty())
                {
                    recipe.env_overrides.emplace_back("ANTHROPIC_AUTH_TOKEN", input.secret);
                }
            }
            else if (has_protocol(input.protocols, "openai-chat"))
            {
                // The OpenRouter/Ori-harness-blog-post recipe
                // (captured from the real blog post
                // — not re-derived from memory
                // here). Flag VALUES ("1") follow this codebase's own
                // existing boolean-env-flag convention; the flag NAMES
                // themselves are the verified part, their exact expected
                // value strings were not independently re-confirmed
                // against a live OpenRouter deployment — flagged here
                // rather than silently asserted as fully verified.
                if (!input.base_url.empty())
                {
                    recipe.env_overrides.emplace_back("ANTHROPIC_BASE_URL", input.base_url);
                }
                recipe.env_overrides.emplace_back("ANTHROPIC_API_KEY", "");
                if (!input.secret.empty())
                {
                    recipe.env_overrides.emplace_back("ANTHROPIC_AUTH_TOKEN", input.secret);
                }
                recipe.env_overrides.emplace_back("CLAUDE_CODE_SKIP_FAST_MODE_ORG_CHECK", "1");
                recipe.env_overrides.emplace_back("CLAUDE_CODE_ENABLE_GATEWAY_MODEL_DISCOVERY", "1");
                recipe.env_overrides.emplace_back("CLAUDE_CODE_SIMPLE_SYSTEM_PROMPT", "1");
            }
            else if (has_protocol(input.protocols, "anthropic-messages"))
            {
                // A plain Anthropic-compatible target (a real Anthropic
                // API key, or a corporate proxy speaking the same wire
                // format) — ANTHROPIC_API_KEY is the credential's real
                // destination here, not AUTH_TOKEN (anthropic_api:
                // ANTHROPIC_API_KEY from the credential ref).
                if (!input.base_url.empty())
                {
                    recipe.env_overrides.emplace_back("ANTHROPIC_BASE_URL", input.base_url);
                }
                if (!input.secret.empty())
                {
                    recipe.env_overrides.emplace_back("ANTHROPIC_API_KEY", input.secret);
                }
            }
            else
            {
                // None of claude_code's known protocols — this harness
                // cannot be driven against this endpoint at all.
                return std::nullopt;
            }

            append_extra_env(recipe.env_overrides, input.extra_env_json);
            return recipe;
        }
    } // namespace

    std::span<const HarnessInfo> known_harnesses()
    {
        return registry();
    }

    const HarnessInfo* find_harness(std::string_view harness_key)
    {
        for (const auto& harness : registry())
        {
            if (harness.key == harness_key)
            {
                return &harness;
            }
        }
        return nullptr;
    }

    std::optional<std::string_view> normalize_harness_key(std::string_view key)
    {
        if (key == "claude_code" || key == "claude-code")
        {
            return "claude_code";
        }
        if (key == "codex")
        {
            return "codex";
        }
        return std::nullopt;
    }

    std::span<const std::string_view> all_harness_capabilities()
    {
        static constexpr std::string_view kAll[] = {
            kCapDeliveryOutcomes, kCapToolResultReceipts, kCapProtocolInterrupt, kCapSlashCompact,
            kCapUsageEvents,      kCapImages,             kCapResume,
        };
        return kAll;
    }

    bool harness_has_protection_parity(std::string_view harness_key, std::string_view platform)
    {
        const auto normalized = normalize_harness_key(harness_key);
        if (!normalized)
        {
            return false;
        }
        const HarnessInfo* harness = find_harness(*normalized);
        return harness != nullptr && harness->protection_parity_platforms.find(platform) != harness->protection_parity_platforms.end();
    }

    bool harness_has_capability(std::string_view harness_key, std::string_view capability)
    {
        const auto normalized = normalize_harness_key(harness_key);
        if (!normalized)
        {
            return false;
        }
        const HarnessInfo* harness = find_harness(*normalized);
        return harness != nullptr && harness->capabilities.find(capability) != harness->capabilities.end();
    }

    std::vector<std::string> harness_capability_list(std::string_view harness_key)
    {
        const auto normalized =
            harness_key.empty() ? std::optional<std::string_view>("claude_code") : normalize_harness_key(harness_key);
        if (!normalized)
        {
            return {};
        }
        const HarnessInfo* harness = find_harness(*normalized);
        if (harness == nullptr)
        {
            return {};
        }
        std::vector<std::string> out;
        for (const auto token : all_harness_capabilities())
        {
            if (harness->capabilities.find(token) != harness->capabilities.end())
            {
                out.emplace_back(token);
            }
        }
        return out;
    }

    std::vector<std::string_view> capabilities_required_by_context_mode(std::string_view context_mode)
    {
        if (context_mode == "rotate")
        {
            return {kCapUsageEvents};
        }
        if (context_mode == "compact")
        {
            return {kCapUsageEvents, kCapSlashCompact};
        }
        return {};
    }

    std::expected<std::string, HarnessRefusal> resolve_harness(const HarnessSelection& selection)
    {
        std::string_view chosen = "claude_code";
        if (!selection.requested.empty())
        {
            chosen = selection.requested;
        }
        else if (!selection.profile_harness.empty())
        {
            chosen = selection.profile_harness;
        }
        else if (!selection.instance_default.empty())
        {
            chosen = selection.instance_default;
        }
        const auto normalized = normalize_harness_key(chosen);
        if (!normalized)
        {
            return std::unexpected(HarnessRefusal{.code = "bad_request", .message = "Unknown harness key."});
        }
        if (*normalized == "codex" && !selection.codex_enabled)
        {
            return std::unexpected(
                HarnessRefusal{.code = "unsupported_harness", .message = "codex is not enabled on this instance"});
        }
        for (const auto token : selection.required_capabilities)
        {
            if (!harness_has_capability(*normalized, token))
            {
                return std::unexpected(HarnessRefusal{
                    .code = "unsupported_harness",
                    .message = "harness " + std::string(*normalized) + " lacks required capability " + std::string(token)});
            }
        }
        const HarnessInfo* info = find_harness(*normalized);
        if (info == nullptr || !info->launchable)
        {
            return std::unexpected(HarnessRefusal{
                .code = "unsupported_harness",
                .message = "harness " + std::string(*normalized) + " has no session adapter in this build"});
        }
        return std::string(*normalized);
    }

    std::expected<std::string, HarnessRefusal> resolve_resume_harness(
        std::string_view saved_harness, std::string_view requested_harness, bool codex_enabled)
    {
        const auto saved = saved_harness.empty() ? std::optional<std::string_view>("claude_code") : normalize_harness_key(saved_harness);
        if (!saved)
        {
            return std::unexpected(HarnessRefusal{
                .code = "unsupported_harness",
                .message = "This session was saved under unknown harness \"" + std::string(saved_harness) + "\"; nothing can resume it."});
        }
        if (!requested_harness.empty())
        {
            const auto requested = normalize_harness_key(requested_harness);
            if (!requested)
            {
                return std::unexpected(HarnessRefusal{.code = "bad_request", .message = "Unknown harness key."});
            }
            if (*requested != *saved)
            {
                return std::unexpected(HarnessRefusal{
                    .code = "unsupported_harness",
                    .message = "A session resumes under the harness it was saved with (" + std::string(*saved) +
                        "); changing harness starts a new session."});
            }
        }
        if (*saved == "codex" && !codex_enabled)
        {
            return std::unexpected(HarnessRefusal{.code = "unsupported_harness", .message = "codex is not enabled on this instance"});
        }
        const HarnessInfo* info = find_harness(*saved);
        if (info == nullptr || !info->launchable)
        {
            return std::unexpected(HarnessRefusal{
                .code = "unsupported_harness",
                .message = "harness " + std::string(*saved) + " has no session adapter in this build"});
        }
        return std::string(*saved);
    }

    AuthModeCapabilities capabilities_for(std::string_view /*harness_key*/, AuthMode /*mode*/)
    {
        // Every (harness, mode) pair known to this registry today
        // supports headless use — the single flag this function exists
        // to flip lives entirely in one place, ready for the day a real
        // harness/mode pair needs a different answer.
        return AuthModeCapabilities{.headless_ok = true};
    }

    std::optional<HarnessRecipe> build_recipe(std::string_view harness_key, const RecipeInput& input)
    {
        const HarnessInfo* harness = find_harness(harness_key);
        if (harness == nullptr)
        {
            return std::nullopt;
        }
        if (std::find(harness->auth_modes.begin(), harness->auth_modes.end(), input.auth_mode) == harness->auth_modes.end())
        {
            return std::nullopt;
        }
        if (harness_key == "claude_code")
        {
            return claude_code_recipe(input);
        }
        return std::nullopt;
    }
} // namespace kaarne::Orchestrator
