// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The CODE-ONLY authority table, keyed on the role POLICY key and the harness
// FAMILY a session actually runs under.
//
// What this file implements:
//  - Closing tasks, writing/merging the primary checkout and
//    interrupting other sessions stay CODE-ONLY and deny-by-default. A new
//    holder is a code review of THIS table, never a data edit: policy data
//    (role_policy_revision.capability_bits, RolePolicyStore.hpp) can only
//    carry the lesser bits (delegate, notify, build-primary, read-all-
//    transcripts, view-processes, context-observer) and the store masks
//    everything else away on write AND on read.
//  - Capabilities by policy: the bits
//    below bind to the POLICY key, not the variant -- an Overseer · codex
//    carries exactly the Overseer · claude set (lane_create/lane_close, ...).
//  - A Codex "verifier" is a NON-MERGING reviewer. This is now an
//    explicit harness check (harness_enforced_capabilities below), not a
//    missing capability: a non-Claude-family session never exercises the
//    primary-write / ff-merge / gated-close bits. Its done report is still
//    checked (policy_requires_report_gate below): being a verifier-like
//    policy never makes the evidence check weaker.
//  - A per-policy permission ceiling; the verifier ceiling is
//    acceptEdits-equivalent (Claude) / workspace-write (Codex), never
//    bypassPermissions / danger-full-access.
//  - A variant whose EFFECTIVE gate bits are non-zero is
//    "gate-bearing" and may only be enabled/launched on a harness with
//    recorded protection parity for this platform (HarnessRegistry.hpp).
//
// Previously the same grants were keyed on the roster profile's NAME
// (Mcp/RoleCapabilities.hpp's {"Chief"|"Overseer"|"Verifier"} table). The
// v98 migration gives exactly those three names the reserved keys below and
// suffixes every other colliding slug ("verifier" lowercase, "VERIFIER",
// "Verifier " ...), so no existing profile gains a right it lacked.
//
// Header-only, DB-free, no registry access: safe from any thread, including
// a write_queue job.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Orchestrator
{
    enum RoleCapability : std::uint32_t
    {
        // work(action="update", status="done") on a task, unconditionally.
        kRoleCapCloseTask = 1u << 0,

        // work(action="update", status="done") only once this session's OWN
        // latest orchestrator(report) is outcome="done" with a verified
        // mergedTip (it passed apply_report_gate — Mcp/ReportGate.hpp).
        kRoleCapCloseTaskAfterGate = 1u << 1,

        // Any write-capable git command against the primary checkout.
        kRoleCapPrimaryWriteAny = 1u << 2,

        // Exactly one `git merge --ff-only <ref>` into the primary checkout,
        // backed by a green gate attestation this session took on that exact
        // sha (REPORT-GATE-4).
        kRoleCapPrimaryMergeFfGated = 1u << 3,

        // orchestrator(action="send", interrupt=true) against the caller's
        // DIRECT spawned_by children.
        kRoleCapInterruptChildren = 1u << 4,

        // session(action="message", to="user") / notify. Also grantable as a
        // LESSER data bit (kPolicyCapNotifyUsers, RolePolicyStore.hpp) —
        // judgement: messaging the human is not a gate on the
        // repository or the work board, so data may grant it (exactly what
        // agent_profile.can_notify_users already did per profile).
        kRoleCapMessageUsers = 1u << 5,

        // The lineage half of send(interrupt=true) + force past the
        // gate-lock guardrail. Chief only.
        kRoleCapInterruptLineage = 1u << 6,

        // Owns a lane
        // branch refs/heads/kaarne/lane-<name> -- `git` lane_create and
        // lane_close. Overseer and Chief. Moving a lane (lane_merge,
        // lane_rebase) is kRoleCapPrimaryMergeFfGated's, not this bit's.
        kRoleCapLaneOwner = 1u << 7,
    };

    // Bits that make a variant "gate-bearing": every bit above
    // except message-users, which data may also grant.
    inline constexpr std::uint32_t kGateBearingCapabilities = kRoleCapCloseTask | kRoleCapCloseTaskAfterGate |
        kRoleCapPrimaryWriteAny | kRoleCapPrimaryMergeFfGated | kRoleCapInterruptChildren | kRoleCapInterruptLineage | kRoleCapLaneOwner;

    inline constexpr std::string_view kHarnessFamilyClaude = "claude";
    inline constexpr std::string_view kHarnessFamilyCodex = "codex";

    // The family a recorded/effective harness key belongs to. Empty (a
    // pre-codex row that never recorded one) is claude: every session before
    // Codex support ran Claude Code. An unknown key has NO family -> no grants.
    [[nodiscard]] constexpr std::string_view harness_family(std::string_view harness) noexcept
    {
        if (harness.empty() || harness == "claude_code" || harness == "claude-code" || harness == "claude")
        {
            return kHarnessFamilyClaude;
        }
        if (harness == "codex")
        {
            return kHarnessFamilyCodex;
        }
        return {};
    }

    struct PolicyGateGrant
    {
        std::string_view policy_key; // role_policy.policy_key
        // The ONE legacy roster profile name the v98 migration (and a later
        // profile create) maps onto this key — exact, case-sensitive.
        std::string_view legacy_profile_name;
        std::uint32_t capabilities = 0;
    };

    // capabilities
    // bind to the POLICY KEY, never to the harness variant -- every variant of
    // a policy (an Overseer · codex as much as an Overseer · claude) carries
    // the same bits. A key NOT listed here has zero gate capabilities.
    inline constexpr std::array<PolicyGateGrant, 3> kPolicyGateGrants{{
        {"chief", "Chief",
            kRoleCapCloseTask | kRoleCapPrimaryWriteAny | kRoleCapInterruptChildren | kRoleCapInterruptLineage | kRoleCapMessageUsers |
                kRoleCapLaneOwner},
        {"overseer", "Overseer", kRoleCapCloseTask | kRoleCapInterruptChildren | kRoleCapMessageUsers | kRoleCapLaneOwner},
        {"verifier", "Verifier", kRoleCapCloseTaskAfterGate | kRoleCapPrimaryMergeFfGated},
    }};

    // The code-table capabilities of a session bound to `policy_key`. The
    // harness only has to be one this file knows (an unknown harness has no
    // family -> 0, fail closed); it does NOT select the bits. Empty key (no
    // policy) -> 0. What a non-Claude family may actually EXERCISE of these
    // bits is the explicit harness check harness_enforced_capabilities below.
    [[nodiscard]] constexpr std::uint32_t policy_gate_capabilities(std::string_view policy_key, std::string_view harness) noexcept
    {
        const std::string_view family = harness_family(harness);
        if (policy_key.empty() || family.empty())
        {
            return 0;
        }
        std::uint32_t caps = 0;
        for (const auto& grant : kPolicyGateGrants)
        {
            if (grant.policy_key == policy_key)
            {
                caps |= grant.capabilities;
            }
        }
        return caps;
    }

    // An EXPLICIT HARNESS CHECK (not a missing capability): a
    // non-Claude-family session is a NON-MERGING reviewer. Whatever bits its
    // policy carries, it never exercises the primary-checkout bits (write,
    // ff-merge) or the gated task close that rides on a merge: the REPORT-GATE
    // then downgrades its done report as before. Every other bit (task close,
    // interrupt, message-users, lane ownership) is exercised as the policy
    // grants it. Applied by SessionAuthority::has_gate and the git tool's
    // caller; the raw bits stay on the binding (the roster's gateCapabilities).
    inline constexpr std::uint32_t kClaudeFamilyOnlyCapabilities = kRoleCapPrimaryWriteAny | kRoleCapPrimaryMergeFfGated | kRoleCapCloseTaskAfterGate;

    [[nodiscard]] constexpr std::uint32_t harness_enforced_capabilities(std::uint32_t policy_bits, std::string_view harness) noexcept
    {
        return harness_family(harness) == kHarnessFamilyClaude ? policy_bits : (policy_bits & ~kClaudeFamilyOnlyCapabilities);
    }

    // Protection parity (hook protection of the primary checkout) is
    // only needed for the bits that act on the primary checkout. The other
    // gate bits are MCP-server-side gates that hold on every harness.
    inline constexpr std::uint32_t kProtectionParityCapabilities = kRoleCapPrimaryWriteAny | kRoleCapPrimaryMergeFfGated;

    // A key the code table names at all (any family) is reserved: the store
    // only assigns it to the exact legacy profile name below.
    [[nodiscard]] constexpr bool policy_key_is_reserved(std::string_view policy_key) noexcept
    {
        for (const auto& grant : kPolicyGateGrants)
        {
            if (grant.policy_key == policy_key)
            {
                return true;
            }
        }
        return false;
    }

    // "Chief" -> "chief" etc.; nullopt for every other name.
    [[nodiscard]] constexpr std::optional<std::string_view> reserved_policy_key_for_profile_name(std::string_view name) noexcept
    {
        for (const auto& grant : kPolicyGateGrants)
        {
            if (grant.legacy_profile_name == name)
            {
                return grant.policy_key;
            }
        }
        return std::nullopt;
    }

    // Does this policy's code-table row hold `capability` (any variant)?
    [[nodiscard]] constexpr bool policy_key_has_capability_in_any_family(std::string_view policy_key, RoleCapability capability) noexcept
    {
        for (const auto& grant : kPolicyGateGrants)
        {
            if (grant.policy_key == policy_key && (grant.capabilities & static_cast<std::uint32_t>(capability)) != 0)
            {
                return true;
            }
        }
        return false;
    }

    // The role CATEGORY (free text, agent_profile.role / role_policy_revision.
    // category) that marks a merging-verifier duty. A
    // STRICTER-CHECK mapping only, never a grant. Case-insensitive ASCII.
    inline constexpr std::string_view kRoleCategoryMergingVerifier = "verifier";

    [[nodiscard]] constexpr bool role_category_is_merging_verifier(std::string_view category) noexcept
    {
        if (category.size() != kRoleCategoryMergingVerifier.size())
        {
            return false;
        }
        for (std::size_t i = 0; i < category.size(); ++i)
        {
            char c = category[i];
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
            if (c != kRoleCategoryMergingVerifier[i])
            {
                return false;
            }
        }
        return true;
    }

    // Per-POLICY "gate-bearing": the code table names the key in any family,
    // or its category is the merging verifier. Used by the REPORT-GATE
    // (a verifier-like policy's done report is checked in EVERY
    // variant, the Codex reviewer's included), the HTTP raw-override refusal
    // and the Codex model-probe fail-closed rule.
    [[nodiscard]] constexpr bool policy_is_gate_bearing(std::string_view policy_key, std::string_view category) noexcept
    {
        return policy_key_is_reserved(policy_key) || role_category_is_merging_verifier(category);
    }

    // Should the REPORT-GATE evidence check apply to an outcome="done"
    // report of a session bound to this policy? Any family holding the merge
    // bit, or the merging-verifier category.
    [[nodiscard]] constexpr bool policy_requires_report_gate(std::string_view policy_key, std::string_view category) noexcept
    {
        return policy_key_has_capability_in_any_family(policy_key, kRoleCapPrimaryMergeFfGated) ||
            role_category_is_merging_verifier(category);
    }

    // ---- Permission ceiling --------------------------------------
    enum class PermissionClass : int
    {
        ReadOnly = 0,     // Claude plan; Codex read-only sandbox
        Ask = 1,          // Claude default / dontAsk / unset (the CLI default)
        AcceptEdits = 2,  // Claude acceptEdits / auto; Codex workspace-write
        Unrestricted = 3, // Claude bypassPermissions; Codex danger-full-access; anything unknown
    };

    [[nodiscard]] constexpr std::string_view permission_class_key(PermissionClass c) noexcept
    {
        switch (c)
        {
        case PermissionClass::ReadOnly:
            return "read_only";
        case PermissionClass::Ask:
            return "ask";
        case PermissionClass::AcceptEdits:
            return "accept_edits";
        case PermissionClass::Unrestricted:
            return "unrestricted";
        }
        return "unrestricted";
    }

    [[nodiscard]] constexpr std::optional<PermissionClass> permission_class_from_key(std::string_view key) noexcept
    {
        if (key == "read_only")
        {
            return PermissionClass::ReadOnly;
        }
        if (key == "ask")
        {
            return PermissionClass::Ask;
        }
        if (key == "accept_edits")
        {
            return PermissionClass::AcceptEdits;
        }
        if (key == "unrestricted")
        {
            return PermissionClass::Unrestricted;
        }
        return std::nullopt;
    }

    // Claude Code --permission-mode -> class. `auto` (a classifier reviews
    // each action) is counted acceptEdits-equivalent —
    // judgement, stated in the slice note: it keeps a per-action check,
    // unlike bypassPermissions. An unknown value fails closed (Unrestricted).
    [[nodiscard]] constexpr PermissionClass claude_permission_class(std::string_view mode) noexcept
    {
        if (mode == "plan")
        {
            return PermissionClass::ReadOnly;
        }
        if (mode.empty() || mode == "default" || mode == "dontAsk")
        {
            return PermissionClass::Ask;
        }
        if (mode == "acceptEdits" || mode == "auto")
        {
            return PermissionClass::AcceptEdits;
        }
        return PermissionClass::Unrestricted;
    }

    // Codex sandbox_mode -> class (the approval policy never widens it: with
    // `never` an out-of-sandbox action just fails, with on-request/untrusted
    // a human decides). Unknown fails closed.
    [[nodiscard]] constexpr PermissionClass codex_permission_class(std::string_view sandbox) noexcept
    {
        if (sandbox == "read-only")
        {
            return PermissionClass::ReadOnly;
        }
        if (sandbox == "workspace-write")
        {
            return PermissionClass::AcceptEdits;
        }
        return PermissionClass::Unrestricted;
    }

    // The ceiling a NEW policy gets: the verifier ceiling for the
    // verifier key, today's unrestricted behaviour for everything else (the
    // owner tightens per policy).
    [[nodiscard]] constexpr PermissionClass default_permission_ceiling_for_key(std::string_view policy_key) noexcept
    {
        return policy_key == "verifier" ? PermissionClass::AcceptEdits : PermissionClass::Unrestricted;
    }
} // namespace kaarne::Orchestrator
