// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/RoleBinding.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/Mcp/AskAiDefault.hpp"
#include "kaarne/Mcp/Error.hpp"
#include "kaarne/Orchestrator/CodexHarness.hpp"
#include "kaarne/Orchestrator/CodexModels.hpp" // codex_advertised_efforts
#include "kaarne/Orchestrator/HarnessRegistry.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Storage/EndpointStore.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/InstanceHarnessSettings.hpp"

#include <algorithm>
#include <cctype>

namespace kaarne::Mcp
{
    namespace
    {
        // An empty surface (the HTTP launch route) keeps the bare message, the
        // same text that route answered with before the shared resolver.
        [[nodiscard]] Error refusal(const LaunchBindingRequest& request, std::string message)
        {
            return Error{.code = ErrorCode::InvalidParams,
                .message = request.surface.empty() ? std::move(message) : request.surface + ": " + std::move(message)};
        }

        [[nodiscard]] Error internal(std::string message)
        {
            return Error{.code = ErrorCode::InternalError, .message = std::move(message)};
        }

        // Is `endpoint_id` a live metered endpoint? Empty id, a
        // vanished row or a read error = false (the roster's resolver dry run
        // reports a vanished endpoint itself).
        [[nodiscard]] bool variant_endpoint_metered(Storage::Database& db, std::string_view endpoint_id)
        {
            if (endpoint_id.empty())
            {
                return false;
            }
            auto endpoint = Storage::find_endpoint(db, endpoint_id);
            return endpoint && endpoint->has_value() &&
                Storage::endpoint_is_metered((*endpoint)->server_kind, (*endpoint)->protocols, (*endpoint)->base_url);
        }

        // A variant revision's effective harness key (empty = the instance
        // default), normalized; empty on an unknown key.
        [[nodiscard]] std::string effective_harness(std::string_view variant_harness, const Storage::InstanceHarnessSettings& instance)
        {
            const std::string_view raw = variant_harness.empty()
                ? std::string_view(instance.default_harness.empty() ? std::string_view("claude_code") : std::string_view(instance.default_harness))
                : variant_harness;
            const auto normalized = Orchestrator::normalize_harness_key(raw);
            return normalized ? std::string(*normalized) : std::string();
        }

        [[nodiscard]] std::string join_keys(const std::vector<Storage::ExecutionVariantRow>& variants)
        {
            std::string out;
            for (const auto& v : variants)
            {
                out += (out.empty() ? "" : ", ") + v.variant_key;
            }
            return out.empty() ? std::string("(none)") : out;
        }
    } // namespace

    std::string SessionAuthority::describe() const
    {
        if (!resolved())
        {
            return label.empty() ? std::string("<none>") : label;
        }
        return binding.policy.policy_key + " \xC2\xB7 " + binding.variant.variant_key + " (" + label + ")";
    }

    std::expected<SessionAuthority, Error> session_authority(Storage::Database& db, const Storage::AgentSessionRow& row)
    {
        SessionAuthority authority;
        authority.label = row.role;
        authority.harness = row.harness;
        Storage::PolicyBindingIds ids;
        if (!row.policy_id.empty())
        {
            ids = Storage::PolicyBindingIds{
                .policy_id = row.policy_id,
                .policy_revision = row.policy_revision,
                .variant_id = row.variant_id,
                .variant_revision = row.variant_revision,
            };
        }
        else if (row.role.empty())
        {
            authority.state = SessionAuthority::State::NoPolicy;
            return authority;
        }
        else
        {
            auto alias = Storage::find_legacy_role_alias(db, row.workspace_id, row.role);
            if (!alias)
            {
                return std::unexpected(alias.error());
            }
            if (!alias->has_value() && is_builtin_ask_ai_candidate(row))
            {
                // launched on the
                // built-in Ask AI default -- its rows, never full trust and
                // never refused-all.
                authority.state = SessionAuthority::State::Resolved;
                authority.builtin_ask_ai_default = true;
                authority.binding = builtin_ask_ai_rows(row.workspace_id);
                authority.gate_bits = Orchestrator::policy_gate_capabilities(authority.binding.policy.policy_key, row.harness);
                return authority;
            }
            if (!alias->has_value())
            {
                authority.state = SessionAuthority::State::Unresolved;
                authority.reason = "session " + row.session_id + " carries role \"" + row.role +
                    "\" but no launch binding and no frozen legacy alias for it (the profile was missing at the v98 migration)";
                return authority;
            }
            ids = **alias;
            authority.via_legacy_alias = true;
        }
        auto loaded = Storage::load_policy_binding(db, ids);
        if (!loaded)
        {
            return std::unexpected(loaded.error());
        }
        if (!loaded->has_value())
        {
            authority.state = SessionAuthority::State::Unresolved;
            authority.reason = "session " + row.session_id + "'s binding (policy " + ids.policy_id + " revision " +
                std::to_string(ids.policy_revision) + ", variant " + ids.variant_id + " revision " + std::to_string(ids.variant_revision) +
                ") cannot be resolved -- a revision is missing or corrupt";
            return authority;
        }
        authority.state = SessionAuthority::State::Resolved;
        authority.binding = std::move(**loaded);
        authority.gate_bits = Orchestrator::policy_gate_capabilities(authority.binding.policy.policy_key, row.harness);
        return authority;
    }

    std::expected<SessionAuthority, Error> session_authority(Storage::Database& db, std::string_view session_id)
    {
        auto row = Storage::get_agent_session(db, session_id);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!row->has_value())
        {
            SessionAuthority authority;
            authority.state = SessionAuthority::State::Unresolved;
            authority.reason = "no agent_session row for " + std::string(session_id);
            return authority;
        }
        return session_authority(db, **row);
    }

    std::string metered_refusal_head(std::string_view variant_label, std::string_view endpoint_label)
    {
        return "execution variant \"" + std::string(variant_label) + "\" runs on metered endpoint \"" + std::string(endpoint_label) +
            "\" (API-billed); ";
    }

    std::expected<MeteredGrantCheck, Error> recheck_metered_grant(
        Storage::Database& db, const Storage::AgentSessionRow& row, bool now_metered, std::string_view endpoint_id)
    {
        const std::string& grant = row.metered_grant;
        if (grant == "admin")
        {
            return MeteredGrantCheck{.grant = grant}; // the human's approval stands
        }
        const std::string head =
            metered_refusal_head(row.role.empty() ? row.session_id : row.role, Storage::endpoint_display_label(db, endpoint_id));
        if (grant.empty())
        {
            // Never granted. Not metered now -> nothing to check. A role-bound
            // session (born through resolve_launch_binding, which stamps a grant on every metered launch) whose
            // binding is metered NOW predates that classification (a re-classified endpoint, a variant moved onto
            // one, a pre-v118 row) -- refused, fail closed. A raw role-less launch has no binding to re-resolve.
            const bool role_bound = !row.policy_id.empty() || !row.role.empty();
            if (!now_metered || !role_bound)
            {
                return MeteredGrantCheck{};
            }
            return MeteredGrantCheck{.refusal = head +
                "the session predates its endpoint's metered classification, so it holds no metered grant to re-spawn under" +
                std::string(kMeteredRefusalTail)};
        }
        constexpr std::string_view kPrefix = "policy:";
        const auto at = grant.rfind('@');
        if (!grant.starts_with(kPrefix) || at == std::string::npos || at <= kPrefix.size())
        {
            return MeteredGrantCheck{.refusal = head + "its recorded grant \"" + grant + "\" cannot be read, so it cannot be re-checked" +
                std::string(kMeteredRefusalTail)};
        }
        const std::string policy_key = grant.substr(kPrefix.size(), at - kPrefix.size());
        auto policy = Storage::find_role_policy_by_key(db, row.workspace_id, policy_key);
        if (!policy)
        {
            return std::unexpected(internal(policy.error().message));
        }
        if (!policy->has_value())
        {
            return MeteredGrantCheck{.refusal = head + "the launching session's policy \"" + policy_key +
                "\" no longer exists, so it does not hold can_launch_metered" + std::string(kMeteredRefusalTail)};
        }
        auto revision = Storage::get_policy_revision(db, (*policy)->policy_id, (*policy)->current_revision);
        if (!revision)
        {
            return std::unexpected(internal(revision.error().message));
        }
        if (!revision->has_value() || !(*revision)->has(Storage::kPolicyCapLaunchMetered))
        {
            return MeteredGrantCheck{.refusal = head + "the launching session's policy \"" + policy_key +
                "\" does not hold can_launch_metered" + std::string(kMeteredRefusalTail)};
        }
        return MeteredGrantCheck{.grant = "policy:" + policy_key + "@" + std::to_string((*policy)->current_revision)};
    }

    Storage::AgentProfileRow LaunchBinding::as_profile() const
    {
        const auto& p = rows.policy_revision;
        const auto& v = rows.variant_revision;
        Storage::AgentProfileRow out;
        out.profile_id = rows.variant.profile_id;
        out.workspace_id = rows.policy.workspace_id;
        out.name = rows.variant.label;
        out.role = p.category;
        out.endpoint_id = v.endpoint_id;
        out.model = v.model;
        out.effort = v.effort;
        out.permission_mode = v.permission_mode;
        out.system_prompt_append = p.system_prompt_append;
        out.allowed_tools_json = p.allowed_tools_json;
        out.can_delegate = p.has(Storage::kPolicyCapDelegate);
        out.can_notify_users = p.has(Storage::kPolicyCapNotifyUsers);
        out.max_delegation_depth = p.max_delegation_depth;
        out.enable_permission_prompts = v.enable_permission_prompts;
        out.can_build_primary_checkout = p.has(Storage::kPolicyCapBuildPrimaryCheckout);
        out.capability_flags = p.capability_bits & Storage::kPolicyProfileFlagBits;
        out.context_mode = v.context_mode;
        out.context_threshold_tokens = v.context_threshold_tokens;
        out.default_brief_ref = p.default_brief_ref;
        out.instruction_mode = v.instruction_mode;
        out.harness = harness;
        return out;
    }

    Storage::PolicyBindingIds LaunchBinding::ids() const
    {
        return Storage::PolicyBindingIds{
            .policy_id = rows.policy.policy_id,
            .policy_revision = rows.policy_revision.revision,
            .variant_id = rows.variant.variant_id,
            .variant_revision = rows.variant_revision.revision,
        };
    }

    std::expected<std::optional<LaunchBinding>, Error> resolve_launch_binding(Storage::Database& db, const LaunchBindingRequest& request)
    {
        if (request.role.empty() && request.variant.empty() && request.rotation_variant_id.empty())
        {
            return std::optional<LaunchBinding>{};
        }
        auto instance = Storage::get_instance_harness_settings(db);
        if (!instance)
        {
            return std::unexpected(internal(instance.error().message));
        }

        std::optional<Storage::ExecutionVariantRow> chosen;
        std::string selected_by;

        if (!request.rotation_variant_id.empty())
        {
            auto variant = Storage::get_execution_variant(db, request.rotation_variant_id);
            if (!variant)
            {
                return std::unexpected(internal(variant.error().message));
            }
            if (!variant->has_value() || !(*variant)->live() || (*variant)->workspace_id != request.workspace_id)
            {
                return std::unexpected(refusal(request,
                    "the predecessor's execution variant " + request.rotation_variant_id +
                        " has been retired -- no fallback to another variant"));
            }
            chosen = **variant;
            selected_by = std::string(Storage::kSelectedByRotation);
            // The successor keeps the predecessor's harness; a
            // variant since moved to another harness refuses the rotation.
            if (!request.harness.empty())
            {
                auto rev = Storage::get_variant_revision(db, chosen->variant_id, chosen->current_revision);
                if (!rev)
                {
                    return std::unexpected(internal(rev.error().message));
                }
                const std::string now_on = rev->has_value() ? effective_harness((*rev)->harness, *instance) : std::string();
                const std::string was_on(Orchestrator::normalize_harness_key(request.harness).value_or(std::string_view(request.harness)));
                if (now_on != was_on)
                {
                    return std::unexpected(refusal(request,
                        "execution variant \"" + chosen->label + "\" now runs on harness \"" + now_on + "\", the predecessor ran on \"" +
                            was_on + "\" -- no silent re-route"));
                }
            }
        }
        else
        {
            if (request.role.empty())
            {
                return std::unexpected(refusal(request, "`variant` needs a `role` (a policy key or a roster name) to belong to"));
            }
            auto by_label = Storage::find_live_variant_by_label(db, request.workspace_id, request.role);
            if (!by_label)
            {
                return std::unexpected(internal(by_label.error().message));
            }
            std::optional<Storage::RolePolicyRow> policy;
            if (by_label->has_value())
            {
                auto found = Storage::get_role_policy(db, (*by_label)->policy_id);
                if (!found)
                {
                    return std::unexpected(internal(found.error().message));
                }
                policy = std::move(*found);
            }
            else
            {
                auto found = Storage::find_role_policy_by_key(db, request.workspace_id, request.role);
                if (!found)
                {
                    return std::unexpected(internal(found.error().message));
                }
                policy = std::move(*found);
            }
            if (!policy)
            {
                // Byte-compatible with the pre-v98 by-name refusal.
                return std::unexpected(refusal(request,
                    "no profile named \"" + request.role +
                        "\" on this workspace's roster (exact match, case-sensitive) — see "
                        "orchestrator(action=\"roster\") for what's available"));
            }
            auto variants = Storage::list_live_variants(db, policy->policy_id);
            if (!variants)
            {
                return std::unexpected(internal(variants.error().message));
            }
            const std::string requested_harness = request.harness.empty()
                ? std::string()
                : std::string(Orchestrator::normalize_harness_key(request.harness).value_or(std::string_view(request.harness)));
            auto harness_of = [&](const Storage::ExecutionVariantRow& v) -> std::expected<std::string, Error> {
                auto rev = Storage::get_variant_revision(db, v.variant_id, v.current_revision);
                if (!rev)
                {
                    return std::unexpected(internal(rev.error().message));
                }
                return rev->has_value() ? effective_harness((*rev)->harness, *instance) : std::string();
            };

            if (!request.variant.empty())
            {
                for (const auto& v : *variants)
                {
                    if (v.variant_key == request.variant)
                    {
                        chosen = v;
                    }
                }
                if (!chosen)
                {
                    return std::unexpected(refusal(request,
                        "policy \"" + policy->policy_key + "\" has no variant \"" + request.variant + "\" (its variants: " +
                            join_keys(*variants) + ") -- no fallback"));
                }
                selected_by = std::string(Storage::kSelectedByExplicit);
            }
            else if (!requested_harness.empty())
            {
                // `harness` with `role` means "this
                // policy's variant on that harness" -- never a different
                // harness under the same model/permission settings.
                std::vector<Storage::ExecutionVariantRow> on_harness;
                for (const auto& v : *variants)
                {
                    auto h = harness_of(v);
                    if (!h)
                    {
                        return std::unexpected(h.error());
                    }
                    if (*h == requested_harness)
                    {
                        on_harness.push_back(v);
                    }
                }
                if (by_label->has_value())
                {
                    for (const auto& v : on_harness)
                    {
                        if (v.variant_id == (*by_label)->variant_id)
                        {
                            chosen = v;
                            selected_by = std::string(Storage::kSelectedByLegacyName);
                        }
                    }
                }
                if (!chosen)
                {
                    if (on_harness.size() != 1)
                    {
                        return std::unexpected(refusal(request,
                            "`harness: \"" + requested_harness + "\"` with role \"" + request.role + "\": policy \"" + policy->policy_key +
                                "\" has " + std::to_string(on_harness.size()) + " variants on that harness (its variants: " +
                                join_keys(*variants) +
                                ") -- a role's harness is chosen by its execution variant; pass `variant` (no fallback)"));
                    }
                    chosen = on_harness.front();
                    selected_by = std::string(Storage::kSelectedByHarness);
                }
            }
            else if (by_label->has_value())
            {
                chosen = **by_label;
                selected_by = std::string(Storage::kSelectedByLegacyName);
            }
            else if (!request.task_preferred_variant.empty())
            {
                for (const auto& v : *variants)
                {
                    if (v.variant_key == request.task_preferred_variant)
                    {
                        chosen = v;
                    }
                }
                if (!chosen)
                {
                    return std::unexpected(refusal(request,
                        "the origin task prefers variant \"" + request.task_preferred_variant + "\", which policy \"" +
                            policy->policy_key + "\" does not have (its variants: " + join_keys(*variants) +
                            ") -- pass `variant` explicitly or fix the task's preferredVariant (no fallback)"));
                }
                selected_by = std::string(Storage::kSelectedByTaskPreference);
            }
            else
            {
                for (const auto& v : *variants)
                {
                    if (v.is_default)
                    {
                        chosen = v;
                    }
                }
                if (!chosen)
                {
                    return std::unexpected(refusal(request,
                        "policy \"" + policy->policy_key + "\" has no workspace default variant -- pass `variant` (its variants: " +
                            join_keys(*variants) + ")"));
                }
                selected_by = std::string(Storage::kSelectedByPolicyDefault);
            }
            if (!request.harness.empty() && selected_by == Storage::kSelectedByExplicit)
            {
                auto h = harness_of(*chosen);
                if (!h)
                {
                    return std::unexpected(h.error());
                }
                if (*h != requested_harness)
                {
                    return std::unexpected(refusal(request,
                        "variant \"" + chosen->variant_key + "\" runs on harness \"" + *h + "\", not \"" + requested_harness +
                            "\" -- drop `harness` or pick the variant that runs there"));
                }
            }
        }

        if (!chosen->enabled || !chosen->approved())
        {
            return std::unexpected(refusal(request,
                "execution variant \"" + chosen->label + "\" (" + chosen->variant_key + ") is " +
                    (!chosen->approved() ? std::string("not owner-approved") : std::string("disabled")) +
                    " -- an owner enables it (no fallback to another variant)"));
        }
        auto rows = Storage::load_current_binding(db, chosen->variant_id);
        if (!rows)
        {
            return std::unexpected(internal(rows.error().message));
        }
        if (!rows->has_value())
        {
            return std::unexpected(refusal(request, "execution variant \"" + chosen->label + "\"'s current revision cannot be resolved"));
        }

        LaunchBinding binding;
        binding.rows = std::move(**rows);
        binding.selected_by = std::move(selected_by);

        Orchestrator::HarnessSelection selection{
            .requested = "",
            .profile_harness = binding.rows.variant_revision.harness,
            .instance_default = instance->default_harness,
            .codex_enabled = instance->codex_enabled,
            .required_capabilities = Orchestrator::capabilities_required_by_context_mode(binding.rows.variant_revision.context_mode),
        };
        auto harness = Orchestrator::resolve_harness(selection);
        if (!harness)
        {
            return std::unexpected(refusal(request, harness.error().message));
        }
        binding.harness = *harness;
        const std::string& key = binding.rows.policy.policy_key;
        binding.gate_bits = Orchestrator::policy_gate_capabilities(key, binding.harness);
        binding.policy_gate_bearing = Orchestrator::policy_is_gate_bearing(key, binding.rows.policy_revision.category);

        // A gate-bearing variant only on a harness with recorded
        // protection parity for this platform.
        if (auto refused = Storage::variant_enablement_refusal(key, binding.harness, Platform::platform_name()))
        {
            return std::unexpected(refusal(request, *refused));
        }
        // A harness capability the variant (or the launch)
        // asks for and the harness lacks is refused here, pre-spawn, naming
        // the harness and the field -- never silently dropped at spawn.
        const std::string effective_effort = request.effort ? *request.effort : binding.rows.variant_revision.effort;
        if (!effective_effort.empty())
        {
            if (!harness_supports_effort(binding.harness))
            {
                return std::unexpected(refusal(request,
                    "execution variant \"" + binding.rows.variant.label + "\": effort \"" + effective_effort +
                        "\" is not supported by harness \"" + binding.harness + "\" -- clear the variant's effort or pick a variant on a harness that supports it"));
            }
            // A Codex session maps effort onto the app-server's
            // reasoning effort (turn/start `effort`); a level Codex has no
            // counterpart for is refused by name, never guessed.
            // The accepted set is the selected model's advertised
            // levels (cached model/list) when known, else the fixed list.
            if (Orchestrator::harness_family(binding.harness) == Orchestrator::kHarnessFamilyCodex)
            {
                const std::string effective_model = request.model ? *request.model : binding.rows.variant_revision.model;
                const auto advertised = request.codex_efforts_lookup ? request.codex_efforts_lookup(effective_model)
                                                                     : Orchestrator::codex_advertised_efforts(effective_model);
                if (const auto bad = codex_effort_refusal(effective_effort, effective_model, advertised ? &*advertised : nullptr))
                {
                    return std::unexpected(refusal(request,
                        "execution variant \"" + binding.rows.variant.label + "\" (harness \"" + binding.harness + "\"): " + *bad +
                            " or clear the variant's effort"));
                }
            }
        }
        // A Codex-catalogue model on claude_code with no endpoint is
        // refused here too, not only at save time -- an older variant may predate the
        // save-time check. (The mirror case, a Claude model on codex, is refused by the
        // launch routes' own Codex model resolution, which also removes the worktree
        // it provisioned first -- resolve_codex_launch_model.)
        if (Orchestrator::harness_family(binding.harness) == Orchestrator::kHarnessFamilyClaude)
        {
            if (const auto bad = variant_model_harness_refusal(binding.rows.variant.label, binding.harness,
                    request.model ? *request.model : binding.rows.variant_revision.model, binding.rows.variant_revision.endpoint_id))
            {
                return std::unexpected(refusal(request, *bad));
            }
        }
        const bool effective_prompts = request.enable_permission_prompts.value_or(binding.rows.variant_revision.enable_permission_prompts);
        if (effective_prompts && !harness_has_approval_bridge(binding.harness))
        {
            return std::unexpected(refusal(request,
                "execution variant \"" + binding.rows.variant.label + "\": enablePermissionPrompts is set, but harness \"" +
                    binding.harness + "\" has no approval bridge (permission prompts reach the dashboard only through a Claude Code session's permission_prompt tool) -- "
                    "launch with enablePermissionPrompts=false or pick a variant on a harness with one"));
        }
        // Claude half of the permission ceiling (the Codex sandbox is checked once the
        // launch has read its config.toml layers -- permission_ceiling_refusal).
        if (Orchestrator::harness_family(binding.harness) == Orchestrator::kHarnessFamilyClaude)
        {
            const auto cls = Orchestrator::claude_permission_class(binding.rows.variant_revision.permission_mode);
            if (auto refused = permission_ceiling_refusal(
                    binding, cls, "permission mode \"" + binding.rows.variant_revision.permission_mode + "\""))
            {
                return std::unexpected(refusal(request, *refused));
            }
        }
        // A deleted endpoint is refused here, before any worktree exists.
        if (!binding.rows.variant_revision.endpoint_id.empty())
        {
            auto endpoint = Storage::find_endpoint(db, binding.rows.variant_revision.endpoint_id);
            if (!endpoint)
            {
                return std::unexpected(internal(endpoint.error().message));
            }
            if (!endpoint->has_value())
            {
                return std::unexpected(refusal(request,
                    "execution variant \"" + binding.rows.variant.label + "\" names endpoint \"" +
                        binding.rows.variant_revision.endpoint_id + "\", which no longer exists"));
            }
            // A METERED endpoint
            // (API-billed -- Storage::endpoint_is_metered, the one rule the
            // endpoint row's `metered` and the badge also read) is launched
            // by an agent session only when that session's own bound policy
            // revision holds can_launch_metered. A principal / the operator
            // (no launcher session) is exempt: the human is the approval.
            // Fail closed: a launcher whose authority is unresolved, or that
            // has no policy at all, is refused. Pre-spawn, never a fallback.
            const auto& ep = **endpoint;
            if (Storage::endpoint_is_metered(ep.server_kind, ep.protocols, ep.base_url))
            {
                binding.metered = true;
                const std::string metered_head = metered_refusal_head(binding.rows.variant.label, ep.label);
                const std::string metered_tail{kMeteredRefusalTail};
                if (request.launcher_session_id.empty())
                {
                    binding.metered_grant = "admin";
                }
                else
                {
                    auto launcher = session_authority(db, request.launcher_session_id);
                    if (!launcher)
                    {
                        return std::unexpected(internal(launcher.error().message));
                    }
                    if (!launcher->resolved())
                    {
                        const std::string why = launcher->unresolved()
                            ? (launcher->reason.empty() ? std::string("its role binding cannot be resolved") : launcher->reason)
                            : std::string("it was launched with no role");
                        return std::unexpected(refusal(request,
                            metered_head + "the launching session \"" + request.launcher_session_id + "\" has no resolved role policy (" +
                                why + "), so it cannot hold can_launch_metered" + metered_tail));
                    }
                    if (!launcher->has_data(Storage::kPolicyCapLaunchMetered))
                    {
                        return std::unexpected(refusal(request,
                            metered_head + "the launching session's policy \"" + launcher->policy_key() +
                                "\" does not hold can_launch_metered" + metered_tail));
                    }
                    binding.metered_grant = "policy:" + launcher->policy_key() + "@" +
                        std::to_string(launcher->binding.policy_revision.revision);
                }
            }
            if (ep.daily_token_budget)
            {
                auto spend = Storage::endpoint_spend_today(db, ep.endpoint_id);
                if (!spend) return std::unexpected(internal(spend.error().message));
                if (spend->spent() >= *ep.daily_token_budget)
                    return std::unexpected(refusal(request, Storage::endpoint_daily_budget_refusal(ep.label, spend->spent(), *ep.daily_token_budget)));
            }
        }
        return std::optional<LaunchBinding>{std::move(binding)};
    }

    std::optional<std::string> codex_effort_refusal(
        std::string_view effort, std::string_view model, const std::vector<std::string>* advertised)
    {
        if (effort.empty() || Orchestrator::codex_reasoning_effort(effort, advertised))
            return std::nullopt;
        const bool from_model = advertised != nullptr && !advertised->empty();
        return "effort \"" + std::string(effort) + "\" is not a Codex reasoning effort (" +
               (from_model ? "model \"" + std::string(model) + "\" advertises: " : std::string("Codex accepts: ")) +
               Orchestrator::codex_reasoning_effort_levels(advertised) + ") -- pick one of those";
    }

    std::optional<std::string> variant_model_harness_refusal(
        std::string_view label, std::string_view harness, std::string_view model, std::string_view endpoint_id)
    {
        if (model.empty())
        {
            return std::nullopt;
        }
        const auto family = Orchestrator::harness_family(harness);
        if (family == Orchestrator::kHarnessFamilyCodex && Orchestrator::looks_like_claude_model(model))
        {
            return "execution variant \"" + std::string(label) + "\" (harness \"" + std::string(harness) + "\"): model \"" +
                std::string(model) + "\" is a Claude model and Codex cannot run it -- pick a Codex model, or run this variant on claude_code";
        }
        if (family == Orchestrator::kHarnessFamilyClaude && endpoint_id.empty() && Orchestrator::codex_model_cache_find(model))
        {
            return "execution variant \"" + std::string(label) + "\" (harness \"" + std::string(harness) + "\"): model \"" +
                std::string(model) + "\" is in the Codex model catalogue, and claude_code with no endpoint can only run Claude models -- "
                "set the variant's harness to codex, or give it a BYOK endpoint";
        }
        return std::nullopt;
    }

    std::optional<std::string> validate_variant_revision(
        Storage::Database& db, const Storage::ExecutionVariantRevisionRow& revision, std::string_view label)
    {
        auto instance = Storage::get_instance_harness_settings(db);
        if (!instance)
        {
            return "cannot read the instance harness settings: " + instance.error().message;
        }
        Orchestrator::HarnessSelection selection{
            .requested = "",
            .profile_harness = revision.harness,
            .instance_default = instance->default_harness,
            .codex_enabled = instance->codex_enabled,
            .required_capabilities = Orchestrator::capabilities_required_by_context_mode(revision.context_mode),
        };
        auto harness = Orchestrator::resolve_harness(selection);
        if (!harness)
        {
            return "execution variant \"" + std::string(label) + "\": " + harness.error().message;
        }
        if (!revision.effort.empty())
        {
            if (!harness_supports_effort(*harness))
            {
                return "execution variant \"" + std::string(label) + "\": effort \"" + revision.effort +
                    "\" is not supported by harness \"" + *harness + "\" -- clear the effort";
            }
            if (Orchestrator::harness_family(*harness) == Orchestrator::kHarnessFamilyCodex)
            {
                const auto advertised = Orchestrator::codex_advertised_efforts(revision.model);
                if (const auto bad = codex_effort_refusal(revision.effort, revision.model, advertised ? &*advertised : nullptr))
                {
                    return "execution variant \"" + std::string(label) + "\" (harness \"" + *harness + "\"): " + *bad +
                        " or clear the variant's effort";
                }
            }
        }
        if (revision.enable_permission_prompts && !harness_has_approval_bridge(*harness))
        {
            return "execution variant \"" + std::string(label) + "\": enablePermissionPrompts is set, but harness \"" + *harness +
                "\" has no approval bridge -- clear it or pick a harness with one";
        }
        return variant_model_harness_refusal(label, *harness, revision.model, revision.endpoint_id);
    }

    Storage::VariantRevisionCheck variant_revision_check(Storage::Database& db)
    {
        return [&db](const Storage::ExecutionVariantRevisionRow& revision, std::string_view, std::string_view label) {
            return validate_variant_revision(db, revision, label);
        };
    }

    bool harness_supports_effort(std::string_view harness)
    {
        // Claude: `--effort`; Codex: turn/start `effort` (per-level check in resolve_launch_binding).
        const auto family = Orchestrator::harness_family(harness);
        return family == Orchestrator::kHarnessFamilyClaude || family == Orchestrator::kHarnessFamilyCodex;
    }

    bool harness_has_approval_bridge(std::string_view harness)
    {
        return Orchestrator::harness_family(harness) == Orchestrator::kHarnessFamilyClaude;
    }

    std::optional<std::string> permission_ceiling_refusal(const LaunchBinding& binding, Orchestrator::PermissionClass cls, std::string_view what)
    {
        const auto ceiling = Orchestrator::permission_class_from_key(binding.rows.policy_revision.permission_ceiling)
                                 .value_or(Orchestrator::PermissionClass::ReadOnly); // corrupt ceiling: fail closed
        if (static_cast<int>(cls) <= static_cast<int>(ceiling))
        {
            return std::nullopt;
        }
        return "execution variant \"" + binding.rows.variant.label + "\": " + std::string(what) + " is " +
            std::string(Orchestrator::permission_class_key(cls)) + ", above policy \"" + binding.rows.policy.policy_key +
            "\"'s permission ceiling " + binding.rows.policy_revision.permission_ceiling;
    }

    nlohmann::json launch_binding_json(const LaunchBinding& binding)
    {
        const auto& r = binding.rows;
        nlohmann::json out{
            {"policyKey", r.policy.policy_key},
            {"policyId", r.policy.policy_id},
            {"policyRevision", r.policy_revision.revision},
            {"variantId", r.variant.variant_id},
            {"variantKey", r.variant.variant_key},
            {"variantLabel", r.variant.label},
            {"variantRevision", r.variant_revision.revision},
            {"selectedBy", binding.selected_by},
            {"harness", binding.harness},
            {"model", r.variant_revision.model},
            {"effort", r.variant_revision.effort},
            {"endpointId", r.variant_revision.endpoint_id},
            {"permissionMode", r.variant_revision.permission_mode},
            {"permissionCeiling", r.policy_revision.permission_ceiling},
            {"instructionMode", r.variant_revision.instruction_mode},
            {"gateCapabilities", binding.gate_bits},
        };
        if (binding.metered) // Sparse
        {
            out["metered"] = true;
            out["meteredGrant"] = binding.metered_grant;
        }
        return out;
    }

    nlohmann::json session_binding_json(const SessionAuthority& authority, const Storage::AgentSessionRow& row)
    {
        if (authority.state == SessionAuthority::State::NoPolicy)
        {
            return nullptr;
        }
        if (authority.unresolved())
        {
            return nlohmann::json{{"unresolved", true}, {"reason", authority.reason}, {"variantLabel", row.role}};
        }
        const auto& b = authority.binding;
        nlohmann::json out{
            {"policyKey", b.policy.policy_key},
            {"policyId", b.policy.policy_id},
            {"policyRevision", b.policy_revision.revision},
            {"variantId", b.variant.variant_id},
            {"variantKey", b.variant.variant_key},
            {"variantLabel", row.role},
            {"variantRevision", b.variant_revision.revision},
            {"selectedBy", row.selected_by.empty() ? std::string(Storage::kSelectedByLegacyName) : row.selected_by},
            {"harness", row.harness},
            {"model", row.model},
            {"gateCapabilities", authority.gate_bits},
        };
        if (authority.via_legacy_alias)
        {
            out["legacyAlias"] = true;
        }
        if (authority.builtin_ask_ai_default)
        {
            out["selectedBy"] = std::string(kSelectedByBuiltinAskAiDefault);
            out["builtinDefault"] = true;
        }
        if (!row.metered_grant.empty()) // Sparse, the grant recorded at birth
        {
            out["metered"] = true;
            out["meteredGrant"] = row.metered_grant;
        }
        return out;
    }

    nlohmann::json gate_capability_names(std::uint32_t mask)
    {
        static constexpr std::pair<Orchestrator::RoleCapability, std::string_view> kNames[] = {
            {Orchestrator::kRoleCapCloseTask, "closeTask"},
            {Orchestrator::kRoleCapCloseTaskAfterGate, "closeTaskAfterGate"},
            {Orchestrator::kRoleCapPrimaryWriteAny, "primaryWriteAny"},
            {Orchestrator::kRoleCapPrimaryMergeFfGated, "primaryMergeFfGated"},
            {Orchestrator::kRoleCapInterruptChildren, "interruptChildren"},
            {Orchestrator::kRoleCapMessageUsers, "messageUsers"},
            {Orchestrator::kRoleCapInterruptLineage, "interruptLineage"},
            {Orchestrator::kRoleCapLaneOwner, "laneOwner"},
        };
        nlohmann::json out = nlohmann::json::array();
        for (const auto& [bit, name] : kNames)
        {
            if ((mask & static_cast<std::uint32_t>(bit)) != 0)
            {
                out.push_back(name);
            }
        }
        return out;
    }

    namespace
    {
        // The role's P fields on its roster row, in the profile row's own conventions (empty text ->
        // null; allowedTools parsed, corrupt -> null) so a card reading either shape sees the same values.
        void add_policy_fields(nlohmann::json& row, const Storage::RolePolicyRevisionRow& p)
        {
            nlohmann::json allowed_tools = nullptr;
            if (!p.allowed_tools_json.empty())
            {
                try
                {
                    allowed_tools = nlohmann::json::parse(p.allowed_tools_json);
                }
                catch (const nlohmann::json::exception&)
                {
                    allowed_tools = nullptr;
                }
            }
            const auto text_or_null = [](const std::string& s) { return s.empty() ? nlohmann::json(nullptr) : nlohmann::json(s); };
            row["systemPromptAppend"] = text_or_null(p.system_prompt_append);
            row["allowedTools"] = std::move(allowed_tools);
            row["capabilities"] = nlohmann::json{
                {"delegate", p.has(Storage::kPolicyCapDelegate)},
                {"notifyUsers", p.has(Storage::kPolicyCapNotifyUsers)},
                {"buildPrimaryCheckout", p.has(Storage::kPolicyCapBuildPrimaryCheckout)},
                {"readAllTranscripts", p.has(Storage::kPolicyCapReadAllTranscripts)},
                {"viewProcesses", p.has(Storage::kPolicyCapViewProcesses)},
                {"contextObserver", p.has(Storage::kPolicyCapContextObserver)},
                {"launchMetered", p.has(Storage::kPolicyCapLaunchMetered)},
            };
            row["maxDelegationDepth"] = p.max_delegation_depth;
            row["defaultBriefRef"] = text_or_null(p.default_brief_ref);
        }
    } // namespace

    std::expected<nlohmann::json, Error> policy_roster_json(
        Storage::Database& db, std::int64_t workspace_id, std::string_view launcher_session_id, bool with_policy_fields)
    {
        auto policies = Storage::list_role_policies(db, workspace_id);
        if (!policies)
        {
            return std::unexpected(policies.error());
        }
        auto instance = Storage::get_instance_harness_settings(db);
        if (!instance)
        {
            return std::unexpected(instance.error());
        }
        nlohmann::json out = nlohmann::json::array();
        for (const auto& policy : *policies)
        {
            auto variants = Storage::list_live_variants(db, policy.policy_id);
            if (!variants)
            {
                return std::unexpected(variants.error());
            }
            if (variants->empty())
            {
                continue; // an orphan left behind by an attach: nothing launches it
            }
            auto revision = Storage::get_policy_revision(db, policy.policy_id, policy.current_revision);
            if (!revision)
            {
                return std::unexpected(revision.error());
            }
            const std::string category = revision->has_value() ? (*revision)->category : std::string();
            nlohmann::json variant_rows = nlohmann::json::array();
            for (const auto& v : *variants)
            {
                auto vrev = Storage::get_variant_revision(db, v.variant_id, v.current_revision);
                if (!vrev)
                {
                    return std::unexpected(vrev.error());
                }
                const std::string harness = vrev->has_value() ? effective_harness((*vrev)->harness, *instance) : std::string();
                nlohmann::json reasons = nlohmann::json::array();
                auto dry = resolve_launch_binding(db, LaunchBindingRequest{
                                                          .workspace_id = workspace_id,
                                                          .role = policy.policy_key,
                                                          .variant = v.variant_key,
                                                          .surface = "",
                                                          .launcher_session_id = std::string(launcher_session_id),
                                                      });
                if (!dry)
                {
                    reasons.push_back(dry.error().message);
                }
                variant_rows.push_back(nlohmann::json{
                    {"variantId", v.variant_id},
                    {"variantKey", v.variant_key},
                    {"label", v.label},
                    {"profileId", v.profile_id},
                    {"variantRevision", v.current_revision},
                    {"harness", harness},
                    {"harnessExplicit", vrev->has_value() && !(*vrev)->harness.empty()},
                    {"model", vrev->has_value() ? (*vrev)->model : std::string()},
                    {"effort", vrev->has_value() ? (*vrev)->effort : std::string()},
                    {"permissionMode", vrev->has_value() ? (*vrev)->permission_mode : std::string()},
                    {"endpointId", vrev->has_value() ? (*vrev)->endpoint_id : std::string()},
                    // The name beside the id -- agents and the dashboard read the same words.
                    {"endpointLabel", Storage::endpoint_display_label(db, vrev->has_value() ? (*vrev)->endpoint_id : std::string())},
                    // The variant's endpoint is metered (Storage::endpoint_is_metered).
                    {"metered", vrev->has_value() && variant_endpoint_metered(db, (*vrev)->endpoint_id)},
                    {"enabled", v.enabled},
                    {"approved", v.approved()},
                    {"isDefault", v.is_default},
                    {"gateCapabilities", Orchestrator::policy_gate_capabilities(policy.policy_key, harness)},
                    {"available", reasons.empty()},
                    {"unavailableReasons", std::move(reasons)},
                });
                if (with_policy_fields) // The variant owns these
                {
                    auto& row = variant_rows.back();
                    const Storage::ExecutionVariantRevisionRow none;
                    const auto& r = vrev->has_value() ? **vrev : none;
                    row["instructionMode"] = r.instruction_mode.empty() ? std::string("replace") : r.instruction_mode;
                    row["enablePermissionPrompts"] = r.enable_permission_prompts;
                    row["contextMode"] = r.context_mode;
                    row["contextThresholdTokens"] = r.context_threshold_tokens;
                    row["gateCapabilityNames"] = gate_capability_names(row.at("gateCapabilities").get<std::uint32_t>());
                    // On the mirror profile, not the revision. A variant with no
                    // mirror carries none of the four, and the page then shows none of them.
                    auto mirror = Storage::get_agent_profile(db, v.profile_id, workspace_id);
                    if (!mirror)
                    {
                        return std::unexpected(mirror.error());
                    }
                    if (mirror->has_value())
                    {
                        row["runMaxTurns"] = (*mirror)->run_max_turns;
                        row["runMaxMinutes"] = (*mirror)->run_max_minutes;
                        row["runMaxTokensW"] = (*mirror)->run_max_tokens_w;
                        row["idleSleepMinutes"] = (*mirror)->idle_sleep_minutes;
                    }
                }
            }
            // The role -> policy
            // reference. policyKey = the group root's key (this role's own
            // key when unshared); sharedWith = every OTHER role of the group
            // that the roster shows (a live variant), as {displayName,
            // policyKey} -- the shape web/views/settings/rolePolicies.js
            // policyReference() joins by displayName. Unshared = own key +
            // [], which the UI reads as "this role only".
            auto group = Storage::policy_share_group(db, policy.policy_id);
            if (!group)
            {
                return std::unexpected(group.error());
            }
            std::string ref_key = policy.policy_key;
            nlohmann::json shared_with = nlohmann::json::array();
            for (const auto& member : group->members)
            {
                if (member.policy_id == group->root_policy_id)
                {
                    ref_key = member.policy_key;
                }
                if (member.policy_id == policy.policy_id)
                {
                    continue;
                }
                auto member_variants = Storage::list_live_variants(db, member.policy_id);
                if (!member_variants)
                {
                    return std::unexpected(member_variants.error());
                }
                if (!member_variants->empty())
                {
                    shared_with.push_back(nlohmann::json{{"displayName", member.display_name}, {"policyKey", member.policy_key}});
                }
            }
            out.push_back(nlohmann::json{
                {"policyKey", policy.policy_key},
                {"policyId", policy.policy_id},
                {"displayName", policy.display_name},
                {"policyRevision", policy.current_revision},
                {"category", category},
                {"permissionCeiling", revision->has_value() ? (*revision)->permission_ceiling : std::string()},
                // The lesser bit, from the current revision (default off).
                {"canLaunchMetered", revision->has_value() && (*revision)->has(Storage::kPolicyCapLaunchMetered)},
                {"gateBearing", Orchestrator::policy_is_gate_bearing(policy.policy_key, category)},
                {"policyRef", nlohmann::json{{"policyKey", ref_key}, {"sharedWith", std::move(shared_with)}}},
                {"variants", std::move(variant_rows)},
            });
            if (with_policy_fields && revision->has_value()) // The role owns these
            {
                add_policy_fields(out.back(), **revision);
            }
        }
        return out;
    }

    std::vector<std::pair<std::string, std::string>> binding_env(std::string_view policy_key, std::uint32_t gate_bits)
    {
        return {
            {"KAARNE_AGENT_POLICY", std::string(policy_key)},
            {"KAARNE_AGENT_CAPS", std::to_string(gate_bits)},
        };
    }

    void append_guard_env(std::vector<std::pair<std::string, std::string>>& env, std::string_view role_label,
        std::string_view policy_key, std::uint32_t gate_bits)
    {
        // Any letter case (Windows names compare without it): the binding's own values never come from `env`.
        const auto is_guard_name = [](std::string_view name) {
            for (const std::string_view suffix : {"AGENT_ROLE", "AGENT_POLICY", "AGENT_CAPS"})
            {
                const std::string guard = std::string(Brand::kEnvPrefix) + std::string(suffix);
                if (name.size() == guard.size() &&
                    std::equal(name.begin(), name.end(), guard.begin(), [](char a, char b) {
                        return std::toupper(static_cast<unsigned char>(a)) == static_cast<unsigned char>(b);
                    }))
                {
                    return true;
                }
            }
            return false;
        };
        std::erase_if(env, [&](const std::pair<std::string, std::string>& entry) { return is_guard_name(entry.first); });
        env.emplace_back("KAARNE_AGENT_ROLE", std::string(role_label));
        for (auto& entry : binding_env(policy_key, gate_bits))
        {
            env.push_back(std::move(entry));
        }
    }
} // namespace kaarne::Mcp
