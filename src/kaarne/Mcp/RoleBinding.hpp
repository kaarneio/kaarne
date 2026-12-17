// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Role policy and execution variants — the
// TWO shared resolvers every role-aware path goes through:
//
//  1. resolve_launch_binding(): ONE launch-time selection of (policy,
//     variant) for MCP launch, HTTP launch, handoff, fanout, vote, rotation
//     and the device launch. Pre-spawn, fail-closed, never a fallback.
//     The returned binding is
//     written into the new agent_session row in the same INSERT.
//
//  2. session_authority(): what an EXISTING session may do, resolved from
//     its own immutable binding (or, for a pre-v98 row, the frozen
//     legacy_role_alias) — never a live by-name profile lookup.
//     Gate (code-table) bits come from Orchestrator/PolicyGates.hpp keyed on
//     the policy key and the session's recorded harness; lesser bits from the
//     bound policy revision.
//
// Both are Storage-only (no AgentSessionRegistry, no mailbox, no write
// queue): safe on a request thread and inside a write_queue job.

#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/PolicyGates.hpp"
#include "kaarne/Storage/AgentProfileStore.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/RolePolicyStore.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Mcp
{
    // ---- session authority ------------------------------------------------------
    struct SessionAuthority
    {
        enum class State
        {
            NoPolicy,   // an ad-hoc session (no role, no binding): zero gate bits, no tool restriction (today's behaviour)
            Resolved,   // bound (or legacy-aliased) and every row present
            Unresolved, // Refused — a role label with no binding/alias, or a missing/corrupt revision
        };
        State state = State::NoPolicy;
        std::string reason;           // Unresolved: why, caller-facing
        std::string label;            // agent_session.role (the variant label)
        std::string harness;          // the session's recorded harness
        bool via_legacy_alias = false;
        // An "Ask AI" row with no
        // binding and no legacy alias, resolved to the built-in default
        // (Mcp/AskAiDefault.hpp) -- `binding` holds those rows, ids empty.
        bool builtin_ask_ai_default = false;
        Storage::ResolvedPolicyBinding binding; // Resolved only
        std::uint32_t gate_bits = 0;  // code table (policy key); has_gate applies the harness check on top

        [[nodiscard]] bool resolved() const { return state == State::Resolved; }
        [[nodiscard]] bool unresolved() const { return state == State::Unresolved; }
        [[nodiscard]] bool has_gate(Orchestrator::RoleCapability capability) const
        {
            return resolved() && (Orchestrator::harness_enforced_capabilities(gate_bits, harness) & static_cast<std::uint32_t>(capability)) != 0;
        }
        [[nodiscard]] bool has_data(Storage::PolicyCapability capability) const
        {
            return resolved() && binding.policy_revision.has(capability);
        }
        [[nodiscard]] const std::string& policy_key() const { return binding.policy.policy_key; }
        // The report-gate evidence check applies to EVERY variant
        // of a verifier-like policy, the zero-bit Codex reviewer included.
        [[nodiscard]] bool report_gate_applies() const
        {
            return resolved() && Orchestrator::policy_requires_report_gate(binding.policy.policy_key, binding.policy_revision.category);
        }
        // "verifier · claude (Verifier)" style label for messages.
        [[nodiscard]] std::string describe() const;
    };

    [[nodiscard]] std::expected<SessionAuthority, Error> session_authority(Storage::Database& db, const Storage::AgentSessionRow& row);
    // A missing agent_session row resolves to Unresolved ("no such session").
    [[nodiscard]] std::expected<SessionAuthority, Error> session_authority(Storage::Database& db, std::string_view session_id);

    // ---- metered guard: the refusal text and the re-spawn re-check ----------
    // Every metered refusal (resolve_launch_binding's, and the re-check below) reads head + why + tail:
    // "execution variant \"<label>\" runs on metered endpoint \"<endpoint>\" (API-billed); <why><tail>".
    [[nodiscard]] std::string metered_refusal_head(std::string_view variant_label, std::string_view endpoint_label);
    inline constexpr std::string_view kMeteredRefusalTail =
        " \xE2\x80\x94 an owner grants it on the role card, or launches from the dashboard (no fallback)";
    // A RE-spawn of an existing session (resume, interrupt-respawn, context
    // rotation) re-checks the grant recorded at birth (agent_session.metered_grant) against what is spawned NOW
    // (`now_metered`: the endpoint / successor binding is metered; `endpoint_id`: the one named in the text):
    // "admin" stands; "policy:<key>@<rev>" re-reads policy <key>'s CURRENT revision in the session's workspace
    // -- the bit gone, the policy gone or an unreadable grant = `refusal`; "" (never granted) stands only while
    // not metered now (or for a raw role-less launch) -- a role-bound session whose binding has since become
    // metered is refused (fail closed). `grant` = what a successor carries ("policy:<key>@<current rev>").
    // Read-only; a running process is never touched.
    struct MeteredGrantCheck
    {
        std::string refusal; // non-empty = refused
        std::string grant;   // when not refused: "" | "admin" | "policy:<key>@<current rev>"
    };
    [[nodiscard]] std::expected<MeteredGrantCheck, Error> recheck_metered_grant(
        Storage::Database& db, const Storage::AgentSessionRow& row, bool now_metered, std::string_view endpoint_id);

    // ---- launch binding -----------------------------------------------------------
    struct LaunchBindingRequest
    {
        std::int64_t workspace_id = 0;
        std::string role;    // a variant LABEL (legacy, byte-compatible) or a POLICY KEY
        std::string variant; // explicit variant key (human direction; wins over a task preference)
        std::string harness; // a per-launch harness: picks that policy's variant on that harness
        // The launch-time values that can differ from the
        // variant's own, so the capability validators check
        // what will actually run. nullopt = the variant's value stands.
        std::optional<bool> enable_permission_prompts; // an explicit enablePermissionPrompts (either direction)
        std::optional<std::string> effort;             // a raw effort layered on the variant (HTTP launch only; MCP refuses it with a role)
        std::optional<std::string> model;              // A raw model layered on the variant (HTTP launch only); picks the Codex advertised-effort set
        std::string task_preferred_variant; // the origin task's preferred_variant (narrows a policy-key launch only)
        std::string rotation_variant_id;    // rotation: the predecessor's variant, pinned
        std::string surface = "orchestrator(action=\"launch\")"; // message prefix; empty = the bare message
        // WHO is launching. Empty = a principal
        // (the dashboard / an HTTP admin) or the bare operator -- exempt from
        // the metered guard, the human is the approval (meteredGrant
        // "admin"). Non-empty = an agent session: a variant on a METERED
        // endpoint (Storage::endpoint_is_metered) is refused unless that
        // session's own bound policy revision holds kPolicyCapLaunchMetered;
        // an unresolved or policy-less launcher is refused (fail closed).
        std::string launcher_session_id;
        // How the Codex branch learns a model's advertised efforts.
        // Null (the default -- the roster dry run, MCP launch) = the cache only
        // (Orchestrator::codex_advertised_efforts), never a spawn. A route that
        // may fetch on a cold cache supplies a callable that does so; it is
        // invoked on the calling thread in the middle of resolution, so it owns
        // dropping the dispatch lock around the fetch.
        std::function<std::optional<std::vector<std::string>>(std::string_view model)> codex_efforts_lookup;
    };

    struct LaunchBinding
    {
        Storage::ResolvedPolicyBinding rows; // CURRENT revisions at launch
        std::string selected_by;
        std::string harness;            // effective, normalized
        std::uint32_t gate_bits = 0;    // code-table bits of the policy (the same for every variant)
        // What the harness may exercise of them (the harness check) -- the guard-hook env value.
        [[nodiscard]] std::uint32_t enforced_gate_bits() const { return Orchestrator::harness_enforced_capabilities(gate_bits, harness); }
        bool policy_gate_bearing = false; // per-POLICY (codex probe fail-closed)
        // The variant's endpoint is metered
        // (Storage::endpoint_is_metered), and how that was granted:
        // "admin" (no launcher session) | "policy:<key>@<rev>" (the launcher's
        // bound policy revision). Empty grant when not metered. Recorded on
        // agent_session.metered_grant (v118).
        bool metered = false;
        std::string metered_grant;

        // The binding's effective settings as an AgentProfileRow, so launch
        // code that consumed a profile keeps consuming one (name = label,
        // role = category; P fields from the policy revision, V fields from
        // the variant revision).
        [[nodiscard]] Storage::AgentProfileRow as_profile() const;
        [[nodiscard]] Storage::PolicyBindingIds ids() const;
    };

    // nullopt when neither `role` nor `variant`/`rotation_variant_id` is set
    // (an ad-hoc, raw-args launch). Error code InvalidParams = a refusal, the
    // message names the reason; anything else is an internal error.
    [[nodiscard]] std::expected<std::optional<LaunchBinding>, Error> resolve_launch_binding(
        Storage::Database& db, const LaunchBindingRequest& request);

    // What the harness behind a
    // launch can honour, keyed on the harness FAMILY (any spelling
    // harness_family accepts; an empty key is claude like a legacy row, an
    // unknown key has no family and so supports neither). Effort: Claude passes `--effort`; Codex maps
    // it onto turn/start `effort` (only the levels codex_reasoning_effort knows --
    // resolve_launch_binding refuses the rest by name). The permission-prompt bridge
    // (--permission-prompt-tool -> permission_prompt) exists only for Claude:
    // the codex adapter answers approval requests itself (decline).
    [[nodiscard]] bool harness_supports_effort(std::string_view harness);
    // session-shaped Codex effort check (a live effort change
    // or a resume of a Codex row). nullopt = acceptable ("" = default, or a
    // level codex_reasoning_effort knows); otherwise the refusal text, built
    // from the same level list as the launch-binding refusal.
    //
    // `advertised` = the selected model's cached model/list levels
    // (Orchestrator::codex_advertised_efforts(model), looked up by the caller);
    // null/empty = the fixed minimal|low|medium|high fallback. With a list the
    // accepted set is EXACTLY it (xhigh when advertised; max / anything else is
    // refused, never clamped) and the text names `model` and the list. Every
    // site -- launch binding, resume/respawn, live change -- shares this text.
    [[nodiscard]] std::optional<std::string> codex_effort_refusal(
        std::string_view effort, std::string_view model = {}, const std::vector<std::string>* advertised = nullptr);
    [[nodiscard]] bool harness_has_approval_bridge(std::string_view harness);

    // The model <-> harness rule, shared by
    // the save-time validator below and resolve_launch_binding (pre-spawn).
    // nullopt = fine. codex + a Claude-shaped model is refused; claude_code with
    // NO endpoint + a model the cached Codex catalogue lists is refused;
    // claude_code WITH an endpoint is allowed (BYOK, HarnessRegistry.hpp: the
    // same harness driving another provider). `label` only words the message.
    [[nodiscard]] std::optional<std::string> variant_model_harness_refusal(
        std::string_view label, std::string_view harness, std::string_view model, std::string_view endpoint_id);

    // The save-time check a variant revision must pass BEFORE it is written
    // (POST/PATCH .../variants) -- the same facts resolve_launch_binding
    // checks pre-spawn: the harness is known, launchable-or-gated and ENABLED on
    // this instance (the refusal names the instance gate), carries the
    // capabilities its context mode needs, supports the effort (a Codex effort
    // against the model's advertised levels, cache only), the model matches the
    // harness (variant_model_harness_refusal), and enablePermissionPrompts has
    // an approval bridge. nullopt = may be saved. Matches
    // Storage::VariantRevisionCheck once bound to `db`.
    [[nodiscard]] std::optional<std::string> validate_variant_revision(Storage::Database& db,
        const Storage::ExecutionVariantRevisionRow& revision, std::string_view label);
    // The check bound for the store entry points (a lambda over `db`).
    [[nodiscard]] Storage::VariantRevisionCheck variant_revision_check(Storage::Database& db);

    // The part that can only run once the harness's own permission
    // inputs are known: refusal text when `cls` exceeds the binding's policy
    // ceiling, nullopt when within it.
    [[nodiscard]] std::optional<std::string> permission_ceiling_refusal(
        const LaunchBinding& binding, Orchestrator::PermissionClass cls, std::string_view what);

    // ---- surfaces ----------------------------------------------------------------
    // {policyKey, policyId, policyRevision, variantId, variantKey, variantLabel,
    //  variantRevision, selectedBy, harness, model, effort, endpointId,
    //  permissionMode, instructionMode, gateCapabilities} + (sparse:
    //  only when metered) metered: true, meteredGrant
    [[nodiscard]] nlohmann::json launch_binding_json(const LaunchBinding& binding);
    // The same shape for an existing session (from its authority), plus
    // `legacyAlias` / `unresolved` markers, and (sparse) the
    // row's recorded metered: true / meteredGrant.
    [[nodiscard]] nlohmann::json session_binding_json(const SessionAuthority& authority, const Storage::AgentSessionRow& row);

    // The roster view of every policy in `workspace_id` with its live
    // variants: [{policyKey, policyId, displayName, policyRevision, category,
    // permissionCeiling, gateBearing, variants:[{variantId, variantKey,
    // label, variantRevision, harness, model, effort, permissionMode,
    // endpointId, enabled, approved, isDefault, gateCapabilities, available, profileId,
    // harnessExplicit (false = the revision stores no harness and inherits the instance default),
    // unavailableReasons[]}]}]. Availability is a DRY RUN of
    // resolve_launch_binding for that exact variant -- the same checks a
    // launch makes, so the reason shown is the reason a launch would give.
    // The dry run is made AS `launcher_session_id` (the calling
    // session; empty = a principal/the operator), so a metered variant the
    // caller may not launch lists that reason; each variant row carries
    // `metered`, each policy row `canLaunchMetered` (its current revision).
    // `with_policy_fields` (the HTTP routes; the
    // MCP roster already carries them on its profile rows) adds the role's P
    // fields to each policy row -- systemPromptAppend, allowedTools,
    // capabilities{delegate, notifyUsers, buildPrimaryCheckout,
    // readAllTranscripts, viewProcesses, contextObserver, launchMetered},
    // maxDelegationDepth, defaultBriefRef (null conventions of the profile
    // row) -- and the V extras to each variant row: instructionMode,
    // enablePermissionPrompts, contextMode, contextThresholdTokens, plus
    // gateCapabilityNames (the gateCapabilities mask decoded).
    [[nodiscard]] std::expected<nlohmann::json, Error> policy_roster_json(Storage::Database& db, std::int64_t workspace_id,
        std::string_view launcher_session_id = {}, bool with_policy_fields = false);
    // The decoded names of a gate-capability mask (PolicyGates.hpp RoleCapability), lowest bit first.
    [[nodiscard]] nlohmann::json gate_capability_names(std::uint32_t mask);

    // Env a spawned (or respawned) process carries for the guard hooks:
    // KAARNE_AGENT_POLICY (policy key) and KAARNE_AGENT_CAPS (decimal gate
    // bits, code table x harness). KAARNE_AGENT_ROLE stays audit-only.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> binding_env(std::string_view policy_key, std::uint32_t gate_bits);

    // The ONE way a launch/respawn adds the guard-hook env.
    // Removes every earlier entry of KAARNE_AGENT_ROLE / KAARNE_AGENT_POLICY /
    // KAARNE_AGENT_CAPS from `env` (ASCII case-insensitive -- Windows env
    // names are, so a later `kaarne_agent_caps` would replace the real one in
    // the child's block), then appends role label + binding_env LAST. Call it
    // AFTER the harness recipe / endpoint env is in `env`: nothing placed
    // before it (a recipe that replaces the list, an endpoint's extra_env)
    // can drop or override the daemon's own values.
    void append_guard_env(std::vector<std::pair<std::string, std::string>>& env, std::string_view role_label,
        std::string_view policy_key, std::uint32_t gate_bits);
} // namespace kaarne::Mcp
