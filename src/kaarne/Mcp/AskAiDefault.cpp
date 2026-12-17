// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/AskAiDefault.hpp"

#include "kaarne/Mcp/Error.hpp"

#include "kaarne/Orchestrator/HarnessRegistry.hpp"
#include "kaarne/Orchestrator/PolicyGates.hpp"
#include "kaarne/Storage/InstanceHarnessSettings.hpp"

#include <string>
#include <utility>

namespace kaarne::Mcp
{
    namespace
    {
        [[nodiscard]] Error cannot_build(std::string reason)
        {
            return Error{.code = ErrorCode::InvalidParams,
                .message = "the built-in \"Ask AI\" default cannot be applied to this launch: " + std::move(reason)};
        }
    } // namespace

    Storage::ResolvedPolicyBinding builtin_ask_ai_rows(std::int64_t workspace_id)
    {
        Storage::ResolvedPolicyBinding rows;
        rows.policy.workspace_id = workspace_id;
        rows.policy.policy_key = std::string(kAskAiDefaultPolicyKey);
        rows.policy.display_name = std::string(kAskAiRoleLabel);
        rows.policy.current_revision = 0;

        rows.policy_revision.revision = 0;
        rows.policy_revision.category = std::string(kAskAiDefaultCategory);
        rows.policy_revision.capability_bits = 0; // no delegate / notify / transcripts / processes / primary build
        rows.policy_revision.max_delegation_depth = 0;
        rows.policy_revision.allowed_tools_json = std::string(kAskAiDefaultAllowedToolsJson);
        rows.policy_revision.permission_ceiling = "unrestricted";

        rows.variant.workspace_id = workspace_id;
        rows.variant.variant_key = std::string(kAskAiDefaultVariantKey);
        rows.variant.label = std::string(kAskAiRoleLabel);
        rows.variant.enabled = true;
        rows.variant.approved_at = "builtin";
        rows.variant.is_default = true;
        rows.variant.current_revision = 0;

        rows.variant_revision.revision = 0;
        rows.variant_revision.harness = std::string(kAskAiDefaultHarness);
        rows.variant_revision.model = std::string(kAskAiDefaultModel);
        rows.variant_revision.instruction_mode = "replace";
        rows.variant_revision.enable_permission_prompts = false;
        rows.variant_revision.context_mode = std::string(kAskAiDefaultContextMode);
        rows.variant_revision.context_threshold_tokens = kAskAiDefaultContextThresholdTokens;
        return rows;
    }

    bool is_builtin_ask_ai_candidate(const Storage::AgentSessionRow& row)
    {
        return row.policy_id.empty() && row.role == kAskAiRoleLabel;
    }

    std::expected<LaunchBinding, Error> builtin_ask_ai_launch_binding(Storage::Database& db, const LaunchBindingRequest& request)
    {
        auto instance = Storage::get_instance_harness_settings(db);
        if (!instance)
        {
            return std::unexpected(Error{.code = ErrorCode::InternalError, .message = instance.error().message});
        }
        LaunchBinding binding;
        binding.rows = builtin_ask_ai_rows(request.workspace_id);
        binding.selected_by = std::string(kSelectedByBuiltinAskAiDefault);

        // The default exists on ONE harness; a launch asking for another is
        // not silently re-routed (audit §3.4 rule 4, same as the resolver).
        Orchestrator::HarnessSelection selection{
            .requested = request.harness,
            .profile_harness = binding.rows.variant_revision.harness,
            .instance_default = instance->default_harness,
            .codex_enabled = instance->codex_enabled,
            .required_capabilities = Orchestrator::capabilities_required_by_context_mode(binding.rows.variant_revision.context_mode),
        };
        auto harness = Orchestrator::resolve_harness(selection);
        if (!harness)
        {
            return std::unexpected(cannot_build(harness.error().message));
        }
        if (*harness != kAskAiDefaultHarness)
        {
            return std::unexpected(cannot_build("it runs on harness \"" + std::string(kAskAiDefaultHarness) + "\", not \"" + *harness + "\""));
        }
        binding.harness = std::move(*harness);
        const std::string& key = binding.rows.policy.policy_key;
        binding.gate_bits = Orchestrator::policy_gate_capabilities(key, binding.harness);
        binding.policy_gate_bearing = Orchestrator::policy_is_gate_bearing(key, binding.rows.policy_revision.category);
        if (binding.gate_bits != 0 || binding.policy_gate_bearing)
        {
            // Never: "ask-ai" is not a code-table key. Refuse rather than
            // ever hand a built-in, unowned binding a gate.
            return std::unexpected(cannot_build("policy key \"" + key + "\" maps to gate capabilities"));
        }
        const bool effective_prompts = request.enable_permission_prompts.value_or(binding.rows.variant_revision.enable_permission_prompts);
        if (effective_prompts && !harness_has_approval_bridge(binding.harness))
        {
            return std::unexpected(cannot_build("enablePermissionPrompts needs an approval bridge on harness \"" + binding.harness + "\""));
        }
        return binding;
    }

    std::expected<AskAiResolution, Error> resolve_launch_binding_with_ask_ai_default(Storage::Database& db, const LaunchBindingRequest& request)
    {
        if (request.role == kAskAiRoleLabel && request.variant.empty() && request.rotation_variant_id.empty())
        {
            // "No profile" = exactly the lookups resolve_launch_binding makes
            // for a role: a live variant by label, else a policy by key.
            auto by_label = Storage::find_live_variant_by_label(db, request.workspace_id, request.role);
            if (!by_label)
            {
                return std::unexpected(Error{.code = ErrorCode::InternalError, .message = by_label.error().message});
            }
            bool absent = !by_label->has_value();
            if (absent)
            {
                auto by_key = Storage::find_role_policy_by_key(db, request.workspace_id, request.role);
                if (!by_key)
                {
                    return std::unexpected(Error{.code = ErrorCode::InternalError, .message = by_key.error().message});
                }
                absent = !by_key->has_value();
            }
            if (absent)
            {
                auto built = builtin_ask_ai_launch_binding(db, request);
                if (!built)
                {
                    return std::unexpected(built.error());
                }
                return AskAiResolution{.binding = std::move(*built), .default_applied = true};
            }
        }
        auto resolved = resolve_launch_binding(db, request);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        return AskAiResolution{.binding = std::move(*resolved), .default_applied = false};
    }
} // namespace kaarne::Mcp
