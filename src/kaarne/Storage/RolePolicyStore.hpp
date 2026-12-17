// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Role policies (WHAT a role may do) separated from execution variants
// (WHICH harness/endpoint/model performs it; schema v98). DDL and table roles:
// RolePolicySchema.hpp.
//
// agent_profile (AgentProfileStore.hpp) stays the editing surface the
// dashboard and the admin CLI already use: every profile mirrors exactly ONE
// execution variant (execution_variant.profile_id). A profile write is synced
// here inside the same SAVEPOINT:
//  - create  -> a new policy (key = slug of the name; the reserved code-table
//               keys only for their exact legacy names, PolicyGates.hpp) and a
//               default, enabled, approved variant, both at revision 1;
//  - update  -> P fields changed: a NEW policy revision (and the same P
//               fields copied onto every sibling profile of a shared policy,
//               so the roster never shows two different authorities for one
//               policy); V fields changed: a NEW variant revision; a rename
//               moves the variant label. Old revisions are never touched
//               (edits reach NEW sessions only);
//  - delete  -> the variant is retired (label freed); its revisions survive
//               for the sessions bound to them.
// Sharing one policy between two variants ("Codex Verifier" as the codex
// variant of the verifier policy) is an explicit owner action,
// attach_variant_to_policy, refused unless every P field is equal (the parity
// check).

#include "kaarne/Error.hpp"
#include "kaarne/Storage/AgentProfileStore.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    // The LESSER capability bits policy data may grant. Bits
    // 0..2 keep agent_profile.capability_flags' own positions
    // (AgentProfileCapability), so a migrated value needs no remapping; the
    // three former per-profile booleans claim bits 8..10. Nothing else is
    // representable: kPolicyDataCapabilityMask is applied on every write and
    // every read, so a hand-edited row with a gate-looking bit set grants
    // nothing (close/merge/primary-write/interrupt live only in the code
    // table, Orchestrator/PolicyGates.hpp).
    enum PolicyCapability : std::int64_t
    {
        kPolicyCapReadAllTranscripts = 1 << 0,
        kPolicyCapViewProcesses = 1 << 1,
        kPolicyCapContextObserver = 1 << 2,
        kPolicyCapDelegate = 1 << 8,
        kPolicyCapNotifyUsers = 1 << 9,
        kPolicyCapBuildPrimaryCheckout = 1 << 10,
        // May this role's
        // sessions launch an execution variant on a METERED (API-billed)
        // endpoint (Storage::endpoint_is_metered)? Default off for every
        // policy; v118 seeds nobody. resolve_launch_binding refuses a
        // session-launched metered variant without it. The profile mirror
        // keeps it in agent_profile.capability_flags at the SAME position
        // (kCapabilityLaunchMetered), like bits 0..2.
        kPolicyCapLaunchMetered = 1 << 11,
    };
    inline constexpr std::int64_t kPolicyDataCapabilityMask = kPolicyCapReadAllTranscripts | kPolicyCapViewProcesses |
        kPolicyCapContextObserver | kPolicyCapDelegate | kPolicyCapNotifyUsers | kPolicyCapBuildPrimaryCheckout |
        kPolicyCapLaunchMetered;
    // The policy bits the profile mirror stores in agent_profile.capability_flags at their own positions
    // (the other three are its bespoke boolean columns).
    inline constexpr std::int64_t kPolicyProfileFlagBits =
        kPolicyCapReadAllTranscripts | kPolicyCapViewProcesses | kPolicyCapContextObserver | kPolicyCapLaunchMetered;

    // selected_by values recorded on agent_session.
    inline constexpr std::string_view kSelectedByExplicit = "explicit";            // `variant` argument (human direction)
    inline constexpr std::string_view kSelectedByLegacyName = "legacy_name";       // role = a variant label
    inline constexpr std::string_view kSelectedByPolicyDefault = "policy_default"; // role = policy key, workspace default
    inline constexpr std::string_view kSelectedByTaskPreference = "task_preference"; // role = policy key, task preferredVariant
    inline constexpr std::string_view kSelectedByHarness = "harness";              // role + harness -> that policy's variant
    inline constexpr std::string_view kSelectedByRotation = "rotation";            // successor of a rotated session

    struct RolePolicyRow
    {
        std::string policy_id;
        std::int64_t workspace_id = 0;
        std::string policy_key;
        std::string display_name;
        std::int64_t current_revision = 1;
        std::string created_at;
        std::string updated_at;
    };

    // The P fields — identical across every variant of a policy.
    struct RolePolicyRevisionRow
    {
        std::string policy_id;
        std::int64_t revision = 1;
        std::string category;          // agent_profile.role (free text, display + the merging-verifier mapping)
        std::int64_t capability_bits = 0; // PolicyCapability bits only
        std::int64_t max_delegation_depth = 0;
        std::string allowed_tools_json; // empty = unrestricted
        std::string system_prompt_append;
        std::string default_brief_ref;
        std::string permission_ceiling = "unrestricted"; // PolicyGates.hpp permission_class_key
        std::optional<std::int64_t> author_id;
        std::string created_at;

        [[nodiscard]] bool has(PolicyCapability bit) const
        {
            return (capability_bits & static_cast<std::int64_t>(bit)) != 0;
        }
    };

    struct ExecutionVariantRow
    {
        std::string variant_id;
        std::int64_t workspace_id = 0;
        std::string policy_id;
        std::string variant_key;
        std::string label;
        std::string profile_id; // empty = not mirrored by a profile (retired)
        bool enabled = true;
        std::optional<std::int64_t> approved_by;
        std::string approved_at; // empty = not approved
        bool is_default = false;
        std::int64_t current_revision = 1;
        std::string retired_at; // empty = live
        std::string created_at;
        std::string updated_at;

        [[nodiscard]] bool approved() const { return !approved_at.empty(); }
        [[nodiscard]] bool live() const { return retired_at.empty(); }
    };

    // The V fields.
    struct ExecutionVariantRevisionRow
    {
        std::string variant_id;
        std::int64_t revision = 1;
        std::string harness; // empty = the instance default harness
        std::string endpoint_id;
        std::string model;
        std::string effort;
        std::string permission_mode;
        std::string instruction_mode = "replace";
        bool enable_permission_prompts = false;
        std::string context_mode = std::string(kContextModeOff);
        std::int64_t context_threshold_tokens = kDefaultContextThresholdTokens;
        std::optional<std::int64_t> author_id;
        std::string created_at;
    };

    struct PolicyBindingIds
    {
        std::string policy_id;
        std::int64_t policy_revision = 0;
        std::string variant_id;
        std::int64_t variant_revision = 0;
    };

    struct ResolvedPolicyBinding
    {
        RolePolicyRow policy;
        RolePolicyRevisionRow policy_revision;
        ExecutionVariantRow variant;
        ExecutionVariantRevisionRow variant_revision;
    };

    // ---- pure helpers -------------------------------------------------------

    // Lowercase ASCII slug: [a-z0-9] kept, every other run -> one '-', trimmed;
    // empty -> "policy". "Senior Implementer" -> "senior-implementer".
    [[nodiscard]] std::string policy_slug(std::string_view name);

    // A profile's P fields as a revision (no ids/timestamps).
    [[nodiscard]] RolePolicyRevisionRow policy_fields_from_profile(const AgentProfileRow& profile);
    // A profile's V fields as a revision (no ids/timestamps).
    [[nodiscard]] ExecutionVariantRevisionRow variant_fields_from_profile(const AgentProfileRow& profile);

    // The P-field parity check: the names of every field
    // that differs, empty = equal. Compares category, capability bits (data
    // mask), max delegation depth, allowed tools, instructions, default brief
    // ref and the permission ceiling.
    [[nodiscard]] std::vector<std::string> policy_field_differences(const RolePolicyRevisionRow& a, const RolePolicyRevisionRow& b);
    [[nodiscard]] bool variant_fields_equal(const ExecutionVariantRevisionRow& a, const ExecutionVariantRevisionRow& b);

    // nullopt = may be enabled; otherwise the precise refusal. A
    // variant is gate-bearing iff the code table grants its policy key a
    // non-zero bit set on its harness's family; such a variant needs recorded
    // protection parity for `platform` on that harness. `harness` must be the
    // EFFECTIVE key (an empty variant harness resolved to the instance
    // default by the caller).
    [[nodiscard]] std::optional<std::string> variant_enablement_refusal(
        std::string_view policy_key, std::string_view harness, std::string_view platform);

    // ---- reads ----------------------------------------------------------------
    [[nodiscard]] std::expected<std::optional<RolePolicyRow>, Error> get_role_policy(Database& db, std::string_view policy_id);
    [[nodiscard]] std::expected<std::optional<RolePolicyRow>, Error> find_role_policy_by_key(
        Database& db, std::int64_t workspace_id, std::string_view policy_key);
    [[nodiscard]] std::expected<std::vector<RolePolicyRow>, Error> list_role_policies(Database& db, std::int64_t workspace_id);
    [[nodiscard]] std::expected<std::optional<RolePolicyRevisionRow>, Error> get_policy_revision(
        Database& db, std::string_view policy_id, std::int64_t revision);
    // Read-only history: every revision of one policy / one variant, oldest
    // first, with whether a RUNNING session is currently bound to it (agent_session.policy_revision /
    // variant_revision). No write counterpart exists: revisions are append-only.
    struct PolicyRevisionListing
    {
        RolePolicyRevisionRow revision;
        bool in_use = false;
        // The history row's "why" -- "ui" | "import" | "diff" | "proposal:<id>"; empty = a
        // pre-v121 row, a legacy profile-route edit or an owner action.
        std::string change_source;
        std::string change_note;
    };
    struct VariantRevisionListing
    {
        ExecutionVariantRevisionRow revision;
        bool in_use = false;
    };
    [[nodiscard]] std::expected<std::vector<PolicyRevisionListing>, Error> list_policy_revisions(Database& db, std::string_view policy_id);
    [[nodiscard]] std::expected<std::vector<VariantRevisionListing>, Error> list_variant_revisions(Database& db, std::string_view variant_id);
    [[nodiscard]] std::expected<std::optional<ExecutionVariantRow>, Error> get_execution_variant(Database& db, std::string_view variant_id);
    [[nodiscard]] std::expected<std::optional<ExecutionVariantRow>, Error> find_live_variant_by_label(
        Database& db, std::int64_t workspace_id, std::string_view label);
    [[nodiscard]] std::expected<std::optional<ExecutionVariantRow>, Error> find_live_variant_by_key(
        Database& db, std::string_view policy_id, std::string_view variant_key);
    [[nodiscard]] std::expected<std::optional<ExecutionVariantRow>, Error> find_variant_by_profile(Database& db, std::string_view profile_id);
    // Live variants of one policy, default first then by key.
    [[nodiscard]] std::expected<std::vector<ExecutionVariantRow>, Error> list_live_variants(Database& db, std::string_view policy_id);
    [[nodiscard]] std::expected<std::optional<ExecutionVariantRevisionRow>, Error> get_variant_revision(
        Database& db, std::string_view variant_id, std::int64_t revision);
    // nullopt when any of the four rows is missing (a corrupt/deleted binding).
    [[nodiscard]] std::expected<std::optional<ResolvedPolicyBinding>, Error> load_policy_binding(Database& db, const PolicyBindingIds& ids);
    // The CURRENT revisions of a variant and its policy.
    [[nodiscard]] std::expected<std::optional<ResolvedPolicyBinding>, Error> load_current_binding(Database& db, std::string_view variant_id);
    // The frozen v98 alias: nullopt = none recorded for this label.
    [[nodiscard]] std::expected<std::optional<PolicyBindingIds>, Error> find_legacy_role_alias(
        Database& db, std::int64_t workspace_id, std::string_view label);

    // ---- profile sync (AgentProfileStore.cpp calls these in its own write) ----
    [[nodiscard]] std::expected<void, Error> sync_policy_for_created_profile(Database& db, const AgentProfileRow& profile);
    [[nodiscard]] std::expected<void, Error> sync_policy_for_updated_profile(
        Database& db, const AgentProfileRow& before, const AgentProfileRow& after, std::optional<std::int64_t> author_id);
    [[nodiscard]] std::expected<void, Error> retire_variant_for_deleted_profile(Database& db, std::string_view profile_id);

    // ---- owner actions (admin HTTP / admin CLI only) --------------------------
    struct VariantActionResult
    {
        bool found = false;
        std::string refusal; // non-empty = refused, nothing written
    };

    // Enable/disable. Enabling re-checks variant_enablement_refusal
    // on the effective harness and stamps approval (enabling it is
    // the approval).
    [[nodiscard]] std::expected<VariantActionResult, Error> set_variant_enabled(
        Database& db, std::int64_t workspace_id, std::string_view variant_id, bool enabled, std::optional<std::int64_t> approver,
        std::string_view platform);
    // The workspace default variant of its policy (one per policy).
    // A variant on a metered endpoint is refused (409 text).
    [[nodiscard]] std::expected<VariantActionResult, Error> set_default_variant(
        Database& db, std::int64_t workspace_id, std::string_view variant_id);
    // Fold a variant into another policy as `variant_key` (e.g. the "Codex
    // Verifier" profile's variant into "verifier" as "codex"). Refused unless
    // the variant's current policy revision has NO P-field difference from
    // the target's current revision. The variant is left DISABLED and must be
    // enabled separately (the variant_enablement_refusal check runs there).
    [[nodiscard]] std::expected<VariantActionResult, Error> attach_variant_to_policy(
        Database& db, std::int64_t workspace_id, std::string_view variant_id, std::string_view target_policy_key,
        std::string_view variant_key);
    // ---- create / edit a variant IN a policy ----
    // The save-time validator both entry points call with the revision they
    // are about to write (Mcp/RoleBinding.hpp validate_variant_revision is the
    // production check; storage never links the Mcp layer). A non-empty
    // return refuses the write, nothing is stored. Null = no check (tests of
    // the store alone).
    using VariantRevisionCheck = std::function<std::optional<std::string>(
        const ExecutionVariantRevisionRow& revision, std::string_view policy_key, std::string_view label)>;

    struct VariantCreateRequest
    {
        std::string variant_key;                       // lowercase slug, unique among the policy's live variants
        std::string harness;                           // REQUIRED: claude_code | codex (never "inherit")
        std::string model;
        std::string effort;
        std::string permission_mode;
        std::string endpoint_id;
        std::optional<std::string> instruction_mode;   // replace | append; unset = the copyFrom's, else replace
        std::string copy_from;                         // a variant id, else a variant key of the SAME policy; empty = none
        std::optional<std::int64_t> author_id;
        // The V extras; set = explicit (wins over copyFrom), the save-time check refuses one the
        // harness cannot honour.
        std::optional<bool> enable_permission_prompts;
        std::optional<std::string> context_mode;
        std::optional<std::int64_t> context_threshold_tokens;
        // The four run caps live on the mirror profile. Unset = the caps of the
        // policy's default variant (a new Chief variant stays uncapped, a capped role's stays capped; no live variant
        // yet = the store defaults); set = explicit (0 = off).
        std::optional<std::int64_t> run_max_turns;
        std::optional<std::int64_t> run_max_minutes;
        std::optional<std::int64_t> run_max_tokens_w;
        std::optional<std::int64_t> idle_sleep_minutes;
    };

    struct VariantCreateResult
    {
        bool found = false;       // false = no such policy / copyFrom source
        std::string refusal;      // non-empty = refused, nothing written
        std::string variant_id;
        std::string profile_id;
        std::string label;        // the derived "<Role display> · <key>" (suffixed when taken)
        std::vector<std::string> carried; // fields copied from copyFrom (informational)
    };

    // ONE SAVEPOINT: the hidden agent_profile mirror (name = the derived
    // label, P fields = the policy's CURRENT revision) and the variant at
    // revision 1 -- DISABLED and unapproved (enabling it is
    // the approval), not default, harness explicit. No throwaway policy, no
    // attach. copyFrom within the harness FAMILY carries model, effort,
    // permission mode, endpoint, instruction mode, and the prompt/context
    // switches the target harness has the capability for; across families it
    // carries instruction mode only. Explicit request fields always win.
    [[nodiscard]] std::expected<VariantCreateResult, Error> create_variant_in_policy(Database& db, std::int64_t workspace_id,
        std::string_view policy_key, const VariantCreateRequest& request, const VariantRevisionCheck& check = {});

    struct VariantPatch
    {
        std::optional<std::string> harness; // non-empty when set
        std::optional<std::string> model;
        std::optional<std::string> effort;
        std::optional<std::string> permission_mode;
        std::optional<std::string> endpoint_id;
        // The variant owns these too.
        std::optional<std::string> instruction_mode; // replace | append
        std::optional<bool> enable_permission_prompts;
        std::optional<std::string> context_mode;     // off | rotate | compact
        std::optional<std::int64_t> context_threshold_tokens;
        // On the mirror profile only, no new variant revision.
        std::optional<std::int64_t> run_max_turns;
        std::optional<std::int64_t> run_max_minutes;
        std::optional<std::int64_t> run_max_tokens_w;
        std::optional<std::int64_t> idle_sleep_minutes;
    };

    struct VariantPatchResult
    {
        bool found = false;
        std::string refusal;
        std::vector<std::string> cleared; // fields dropped because the new harness lacks the capability
    };

    // A new variant revision through the ONE profile sync path
    // (update_agent_profile -> sync_policy_for_updated_profile). `check`
    // sees the revision that would be written. Switching to a harness that
    // lacks the approval bridge / the context mode's capabilities clears
    // enablePermissionPrompts / contextMode (named in `cleared`);
    // so does SETTING one of them on a harness without the capability.
    [[nodiscard]] std::expected<VariantPatchResult, Error> update_variant_in_policy(Database& db, std::int64_t workspace_id,
        std::string_view policy_key, std::string_view variant_key, const VariantPatch& patch, const VariantRevisionCheck& check = {});

    // ---- The role owns P, the profile is a DERIVED mirror ----
    // The P fields of one edit; unset = keep. Capability bits: `set_bits` are
    // turned on, `clear_bits` off (both masked to kPolicyDataCapabilityMask;
    // gate bits never live here, PolicyGates.hpp).
    struct RolePolicyPatch
    {
        std::optional<std::string> category;
        std::optional<std::string> system_prompt_append; // "" clears
        std::optional<std::string> allowed_tools_json;   // "" = unrestricted
        std::optional<std::int64_t> max_delegation_depth; // 0..5
        std::optional<std::string> default_brief_ref;    // "" clears
        std::int64_t set_bits = 0;
        std::int64_t clear_bits = 0;
        std::optional<std::int64_t> author_id;
    };
    struct RolePolicyPatchResult
    {
        bool found = false;
        std::string refusal;            // non-empty = refused, nothing written
        bool changed = false;           // false = every field already equal (no revision written)
        std::int64_t policy_revision = 0; // the policy's current revision after the call
    };
    // ONE SAVEPOINT: a new policy revision (N+1) with the patched P fields
    // (the permission ceiling carried forward), every live mirror profile of
    // the policy refreshed FROM that revision (role, allowed tools, the three
    // boolean bits, capability_flags' policy bits, depth, instructions, brief
    // ref), then the share group reached exactly as a set-ceiling or profile
    // edit reaches it (propagate_to_share_group). Nothing is written when no
    // field changes.
    [[nodiscard]] std::expected<RolePolicyPatchResult, Error> update_role_policy(
        Database& db, std::int64_t workspace_id, std::string_view policy_key, const RolePolicyPatch& patch);

    // "+ New role": a policy (key allocated from the display name exactly as a
    // profile create does) at revision 1, and its first variant through
    // create_variant_in_policy (disabled, unapproved, mirror profile, label
    // derived) -- made the workspace default unless its endpoint is metered --
    // all inside ONE outer SAVEPOINT: any refusal or error
    // rolls the policy back too, nothing is left behind.
    struct RoleCreateRequest
    {
        std::string display_name;
        std::string category;  // empty = the policy key
        VariantCreateRequest variant; // variant_key empty = "claude" / "codex" by harness; copy_from is ignored
    };
    struct RoleCreateResult
    {
        std::string refusal; // non-empty = refused, nothing written
        std::string policy_id;
        std::string policy_key;
        std::string variant_key; // the key used (defaulted from the harness when the request had none)
        VariantCreateResult variant;
    };
    [[nodiscard]] std::expected<RoleCreateResult, Error> create_role_policy(
        Database& db, std::int64_t workspace_id, const RoleCreateRequest& request, const VariantRevisionCheck& check = {});

    // Retire one live variant (its revisions stay for the sessions bound to
    // them; its mirror profile is deleted the way a profile delete does it).
    // Refused for the policy's LAST live variant and for a variant a RUNNING
    // session is bound to (the refusal names those sessions). found=false =
    // no such policy / live variant.
    [[nodiscard]] std::expected<VariantActionResult, Error> retire_variant_in_policy(
        Database& db, std::int64_t workspace_id, std::string_view policy_key, std::string_view variant_key);

    // A new policy revision with `ceiling` (permission_class_key).
    [[nodiscard]] std::expected<VariantActionResult, Error> set_policy_permission_ceiling(
        Database& db, std::int64_t workspace_id, std::string_view policy_key, std::string_view ceiling,
        std::optional<std::int64_t> author_id);
    // re-pin every RUNNING session of `policy_key` (bound, or
    // legacy-aliased onto it) to the policy's current revision and its own
    // variant's current revision (the daemon-read context policy follows;
    // the live process keeps the model/effort/harness/endpoint it was
    // spawned with -- the row's own columns). Returns the number of sessions
    // moved; nullopt = no such policy.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> apply_policy_to_running_sessions(
        Database& db, std::int64_t workspace_id, std::string_view policy_key);

    // ---- the role -> policy reference ----
    // A role (a role_policy row: its key, display name and category) may
    // SHARE the policy of another role. Sharing is materialised, never a
    // read-time indirection, so the launch path and every binding are exactly
    // what they were:
    //  - the referencing role keeps its own policy_id, policy_key, category
    //    and revisions. Sessions bind to ITS revision; gate bits stay keyed on
    //    ITS key and category, so sharing never moves gate authority;
    //  - share writes ONE new revision of the role holding the group root's
    //    current P fields (everything but category, which is the role's own
    //    identity), and syncs those fields onto the role's live profiles so a
    //    later roster edit cannot silently revert them. Nothing is written
    //    when the fields are already equal;
    //  - while shared, an edit of ANY member (set-ceiling, or a profile
    //    P-field edit) writes the same fields as a new revision of every
    //    other member in the same SAVEPOINT. Each running session keeps the
    //    revision it is bound to;
    //  - unshare drops the reference. The role keeps its own copy at the
    //    current revision, which already holds the shared content.
    // One level only: a group is a root plus the roles referencing it. A
    // share of a referencing role's key means its root; a role that others
    // reference cannot itself join another group.
    struct PolicyShareGroup
    {
        std::string root_policy_id;
        std::vector<RolePolicyRow> members; // root + every referencing role, by policy_key; just the policy when unshared
    };
    // The group `policy_id` belongs to (just itself when unshared).
    [[nodiscard]] std::expected<PolicyShareGroup, Error> policy_share_group(Database& db, std::string_view policy_id);

    // Admin action: role `role` (a policy key, or else an exact display name,
    // in `workspace_id`) now shares the policy of `policy_key` (its root).
    // found=false = no such policy_key. A refusal means nothing was written:
    // an unknown or ambiguous role, the root itself, a role that others
    // reference (no chains), or a role with no live variant. Already sharing
    // that root is a no-op success.
    [[nodiscard]] std::expected<VariantActionResult, Error> share_policy_with_role(Database& db, std::int64_t workspace_id,
        std::string_view policy_key, std::string_view role, std::optional<std::int64_t> author_id);
    // Admin action: the reference is dropped and the role owns its copy
    // again. `role` empty means the role `policy_key` names, which must
    // reference a group. `role` given means that role, which must share
    // `policy_key`'s group. The root of a group with members needs `role`.
    [[nodiscard]] std::expected<VariantActionResult, Error> unshare_policy(
        Database& db, std::int64_t workspace_id, std::string_view policy_key, std::string_view role);

    // ---- policy import ----
    // ONE SAVE = ONE POLICY REVISION. Every content save that changes
    // something writes exactly one new policy revision (N+1), and one new
    // variant revision per variant whose V fields changed:
    //  - a P-field change: the revision update_role_policy / the profile sync
    //    already wrote (unchanged);
    //  - a V-only change (update_variant_in_policy, a legacy profile edit
    //    through sync_policy_for_updated_profile) or a variant created in an
    //    existing policy (create_variant_in_policy): a policy revision that
    //    COPIES the current P fields (no mirror refresh, no share-group reach:
    //    no P field moved);
    //  - a multi-step save (import_role_policy, create_role_policy) bumps at
    //    most ONCE, at its end, however many variants it touched (a new role
    //    stays at revision 1).
    // A save that changes nothing writes nothing. Owner flag actions
    // (enable/disable/default/attach/share/retire) are not content edits.
    // The format name the exporter WRITES and the shipped
    // packaging/policies files carry, and the ONLY name a reader accepts (is_role_policy_document_format).
    // The pre-rename spelling is no longer read; a document that carries it is refused like any other name.
    inline constexpr std::string_view kRolePolicyDocumentFormat = "kaarne.role-policy/1";
    [[nodiscard]] constexpr bool is_role_policy_document_format(std::string_view format) noexcept
    {
        return format == kRolePolicyDocumentFormat;
    }

    // The rows the export document is built from (Mcp serialises them; the
    // document names an endpoint by endpointId only — never a credential).
    // The four run caps of a variant's mirror profile (0 = off). Not part of the variant revision.
    struct VariantRunCaps
    {
        std::int64_t run_max_turns = 0;
        std::int64_t run_max_minutes = 0;
        std::int64_t run_max_tokens_w = 0;
        std::int64_t idle_sleep_minutes = 0;
    };
    struct RolePolicyExport
    {
        RolePolicyRow policy;
        RolePolicyRevisionRow revision;
        std::vector<std::pair<ExecutionVariantRow, ExecutionVariantRevisionRow>> variants; // live, default first then by key
        std::map<std::string, VariantRunCaps> run_caps; // by variant_key, from the mirror profile
    };
    // nullopt = no such policy in the workspace.
    [[nodiscard]] std::expected<std::optional<RolePolicyExport>, Error> export_role_policy(
        Database& db, std::int64_t workspace_id, std::string_view policy_key);

    // An imported document, already parsed. Every optional left unset means
    // "keep the stored value" on an update and "the default" on a create.
    struct RolePolicyDocumentVariant
    {
        std::string variant_key;
        std::optional<std::string> harness;
        std::optional<std::string> model;
        std::optional<std::string> effort;
        std::optional<std::string> permission_mode;
        std::optional<std::string> endpoint_id;
        std::optional<std::string> instruction_mode;
        std::optional<bool> enable_permission_prompts;
        std::optional<std::string> context_mode;
        std::optional<std::int64_t> context_threshold_tokens;
        // Unset = keep (update) / the policy default variant's (create).
        std::optional<std::int64_t> run_max_turns;
        std::optional<std::int64_t> run_max_minutes;
        std::optional<std::int64_t> run_max_tokens_w;
        std::optional<std::int64_t> idle_sleep_minutes;
    };
    struct RolePolicyDocument
    {
        std::string key;
        std::string display_name;
        std::optional<std::string> prompt; // system_prompt_append; "" clears
        std::optional<std::string> category;
        std::int64_t set_bits = 0;   // capabilities named true
        std::int64_t clear_bits = 0; // capabilities named false
        std::optional<std::int64_t> max_delegation_depth;
        std::optional<std::string> allowed_tools_json; // "" = unrestricted
        std::optional<std::string> default_brief_ref;  // "" clears
        std::optional<std::string> permission_ceiling; // must equal the stored (or, on create, the default) ceiling
        std::vector<RolePolicyDocumentVariant> variants;
    };

    struct PolicyFieldChange
    {
        std::string field;  // wire name ("category", "capabilities.delegate", "model", ...)
        std::string before; // display text ("" / "true" / "300000" / JSON for allowedTools)
        std::string after;
    };
    struct VariantImportChange
    {
        std::string variant_key;
        bool create = false;
        std::vector<PolicyFieldChange> changes;
    };
    enum class PolicyEditRefusal
    {
        None,
        NotFound, // 404
        Conflict, // 409 conflict
        Stale,    // 409 stale_revision
    };
    struct RolePolicyImportOptions
    {
        bool apply = false;
        bool create = false;
        std::optional<std::int64_t> expect_revision; // apply of an existing policy: must equal its current revision
        std::optional<std::int64_t> author_id;
        VariantRevisionCheck check;
    };
    struct RolePolicyImportResult
    {
        PolicyEditRefusal refusal_kind = PolicyEditRefusal::None;
        std::string refusal; // non-empty = refused, nothing written
        bool exists = false;
        std::int64_t current_revision = 0; // the stored revision the preview was computed against (0 = new role)
        bool changed = false;
        std::vector<PolicyFieldChange> policy_changes;
        std::string prompt_before;
        std::string prompt_after;
        std::vector<VariantImportChange> variant_changes;
        std::vector<std::string> untouched_variants; // live variants the document does not name
        std::vector<std::string> ignored;            // document fields import never writes (displayName on an update)
        // apply only:
        bool applied = false;
        std::int64_t policy_revision = 0;
        std::vector<std::pair<std::string, std::int64_t>> variant_revisions; // variant key -> current revision after the save
        std::vector<std::string> created;                                     // variant keys created
        std::vector<std::string> cleared;                                     // "<variantKey>.<field>" dropped for a harness without the capability
    };
    // Preview (options.apply false: read-only) or apply (ONE SAVEPOINT, ONE
    // policy revision) of a whole document. Unknown key: refused NotFound
    // unless options.create (then exactly that key, revision 1, variants
    // disabled + unapproved, the first one default unless metered). A
    // variant the document does not name is left untouched; one with an
    // unknown key is created like create_variant_in_policy.
    [[nodiscard]] std::expected<RolePolicyImportResult, Error> import_role_policy(
        Database& db, std::int64_t workspace_id, const RolePolicyDocument& document, const RolePolicyImportOptions& options);

    // ---- the prompt as a unified diff ----
    // The base a diff names in its `---` header: the path's basename is
    // "<key>@<N>.prompt" (or "<key>@<N>", "<key>.prompt@<N>"), tab/timestamp
    // ignored. nullopt = no `---` line or no "@<N>".
    struct PromptDiffBase
    {
        std::string key;
        std::int64_t revision = 0;
    };
    [[nodiscard]] std::optional<PromptDiffBase> parse_prompt_diff_base(std::string_view diff);

    struct UnifiedDiffApplication
    {
        bool ok = false;
        bool malformed = false; // true = not a (single-file) unified diff; false + !ok = a hunk does not apply
        std::string text;       // the patched text when ok
        std::string error;
    };
    // STRICT application: every context and '-' line must match the original
    // at the hunk's stated position (no fuzz, no offset). Handles "\ No
    // newline at end of file". When `original` holds no '\r', a trailing
    // '\r' on a diff line is ignored (a CRLF-saved diff of an LF text).
    [[nodiscard]] UnifiedDiffApplication apply_unified_diff(std::string_view original, std::string_view diff);

    struct PromptPatchResult
    {
        PolicyEditRefusal refusal_kind = PolicyEditRefusal::None;
        std::string refusal;
        bool malformed = false; // the refusal is a 400 (header / not a diff), not a 409
        std::int64_t base_revision = 0;
        std::int64_t current_revision = 0;
        bool changed = false;
        std::string before;
        std::string after;
        bool applied = false;
        std::int64_t policy_revision = 0;
    };
    // Preview (apply false) or apply of `diff` to the prompt of `policy_key`.
    // The header's key must be `policy_key` and its revision the policy's
    // CURRENT revision (else Stale, nothing written); the apply re-checks it
    // inside the caller's write. An apply writes ONE policy revision through
    // update_role_policy (mirror + share group), nothing when unchanged.
    [[nodiscard]] std::expected<PromptPatchResult, Error> patch_role_policy_prompt(Database& db, std::int64_t workspace_id,
        std::string_view policy_key, std::string_view diff, bool apply, std::optional<std::int64_t> author_id);

    // ---- the revision's "why" (v121 change_source / change_note) ----
    // Every policy revision written on this thread while one is alive carries
    // `source` (and `note`). Nested scopes keep the OUTERMOST source (an
    // import that runs update_role_policy stays "import"). The store sets its
    // own for import ("import"), a diff ("diff") and a proposal
    // ("proposal:<id>"); a route wraps an A-2 save in "ui". With none alive
    // the columns are not written at all (NULL) -- which is also what keeps
    // a pre-v121 migration step that seeds revisions working.
    class ScopedPolicyChangeSource
    {
    public:
        explicit ScopedPolicyChangeSource(std::string_view source, std::string_view note = {});
        ~ScopedPolicyChangeSource();
        ScopedPolicyChangeSource(const ScopedPolicyChangeSource&) = delete;
        ScopedPolicyChangeSource& operator=(const ScopedPolicyChangeSource&) = delete;

    private:
        // The strings live here; the thread-local the store reads only
        // points at them, so it has no destructor (RolePolicyStore.cpp says why that matters).
        std::string source_;
        std::string note_;
        bool owner_ = false;
    };

    // ---- prompt proposals (v121 role_policy_proposal) ----
    // An agent session or a Contributor PROPOSES a prompt change as a unified
    // diff against the policy's current revision; a Maintainer applies or
    // rejects it (the route refuses agents). A proposal whose base revision
    // has moved is never auto-rejected: apply answers Stale.
    struct RolePolicyProposalRow
    {
        std::string proposal_id;
        std::int64_t workspace_id = 0;
        std::string policy_id;
        std::string policy_key;
        std::int64_t base_revision = 0;
        std::string diff;
        std::string rationale;
        std::string status; // pending | applied | rejected
        std::string proposed_by_session;
        std::optional<std::int64_t> proposed_by_principal;
        std::string created_at;
        std::optional<std::int64_t> decided_by;
        std::string decided_at;
        std::string decision_note;
        std::optional<std::int64_t> applied_revision;
    };
    struct ProposalResult
    {
        PolicyEditRefusal refusal_kind = PolicyEditRefusal::None;
        std::string refusal;
        bool malformed = false; // a 400 (bad diff header, not a diff, empty rationale)
        std::optional<RolePolicyProposalRow> proposal;
        std::int64_t policy_revision = 0; // apply: the policy's revision after the save
    };
    // Validates like a diff preview (header names the CURRENT revision, the
    // hunks apply, the text changes) and stores a pending row.
    [[nodiscard]] std::expected<ProposalResult, Error> create_role_policy_proposal(Database& db, std::int64_t workspace_id,
        std::string_view policy_key, std::string_view diff, std::string_view rationale, std::string_view proposed_by_session,
        std::optional<std::int64_t> proposed_by_principal);
    // nullopt = no such policy. `status` empty = every status. Newest first.
    [[nodiscard]] std::expected<std::optional<std::vector<RolePolicyProposalRow>>, Error> list_role_policy_proposals(
        Database& db, std::int64_t workspace_id, std::string_view policy_key, std::string_view status);
    // nullopt = no such policy, or no such proposal of it.
    [[nodiscard]] std::expected<std::optional<RolePolicyProposalRow>, Error> get_role_policy_proposal(
        Database& db, std::int64_t workspace_id, std::string_view policy_key, std::string_view proposal_id);
    // ONE SAVEPOINT: the diff applied through patch_role_policy_prompt (one
    // policy revision, change_source "proposal:<id>") and the row marked
    // applied. Refused (nothing written, the row stays pending) when it is not
    // pending, the base moved (Stale) or a hunk no longer applies.
    [[nodiscard]] std::expected<ProposalResult, Error> apply_role_policy_proposal(Database& db, std::int64_t workspace_id,
        std::string_view policy_key, std::string_view proposal_id, std::optional<std::int64_t> decided_by);
    [[nodiscard]] std::expected<ProposalResult, Error> reject_role_policy_proposal(Database& db, std::int64_t workspace_id,
        std::string_view policy_key, std::string_view proposal_id, std::optional<std::int64_t> decided_by, std::string_view note);

    // ---- profile parity check ---------------------------------------
    // Compares two roster entries' CURRENT policy revisions field by field
    // (every P field, the permission ceiling included) and checks each
    // variant's permission mode against its own policy's ceiling
    // (Claude modes; a Codex sandbox is only known at launch). `differences`
    // non-empty = not at parity. `notes` carries the code-table gate bits each
    // entry holds on its harness family (informational: a Codex variant of a
    // gate-bearing policy holding none is by design, not drift).
    struct ProfileParityReport
    {
        bool a_found = false;
        bool b_found = false;
        std::vector<std::string> differences;
        std::vector<std::string> notes;
    };
    [[nodiscard]] std::expected<ProfileParityReport, Error> check_profile_parity(
        Database& db, std::int64_t workspace_id, std::string_view label_a, std::string_view label_b);

    // ---- task.preferred_variant --------------------------------------
    // "" when unset or no such task.
    [[nodiscard]] std::expected<std::string, Error> get_task_preferred_variant(Database& db, std::string_view task_id);
    // The setter's validation alone (read-only), so a caller can refuse a
    // bad key BEFORE applying sibling fields: false = no such task; "" is
    // always fine; a non-empty key must be a slug AND name a live, enabled
    // execution variant in the task's workspace -- else the one refusal text.
    // Refused too when ANY live variant of that key in the
    // workspace runs on a metered endpoint (fail closed; names them) -- that
    // refusal's Error.code is kPreferredVariantMeteredRefusal (HTTP 409).
    inline constexpr int kPreferredVariantMeteredRefusal = 409;
    [[nodiscard]] std::expected<bool, Error> check_task_preferred_variant(Database& db, std::string_view task_id, std::string_view variant_key);
    // false = no such task. Empty clears. Validates like the check above and
    // records a work_edit_history row (field "preferred_variant", old value in
    // old_value, `"old" -> "new"` in reason) with the clear/set, atomically.
    [[nodiscard]] std::expected<bool, Error> set_task_preferred_variant(
        Database& db, std::string_view task_id, std::string_view variant_key, std::optional<std::int64_t> edited_by = std::nullopt);

    // ---- v98 migration data step (Schema.cpp) ---------------------------------
    // One policy + one default variant per existing profile, plus the frozen
    // legacy_role_alias. Idempotent: a profile already mirrored is skipped.
    [[nodiscard]] std::expected<void, Error> seed_policies_from_profiles(Database& db);
} // namespace kaarne::Storage
