// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The roster: orchestrator(action=
// "launch")'s own role= capability boundary. As simple as a user
// assigning agents for the main agent to use:
// a per-workspace named list of {name, role, endpoint, model, effort,
// permissionMode, systemPromptAppend?, allowedTools?} rows a lead may
// launch by NAME, never by handing out raw model/endpoint/credential
// args itself. Real CRUD (unlike role_default's one-row-per-(workspace,
// role) upsert) — same shape as EndpointStore.hpp's own endpoint_preset,
// just workspace-scoped instead of endpoint-scoped: an operator can
// build any number of named profiles ("Implementer", "Verifier",
// "Scout", ...), each pointing at whatever endpoint/model/effort/
// permission_mode combo makes sense for that role.
//
// allowed_tools is stored (a JSON array of tool names, empty = no
// restriction recorded) and actually enforced: Server::enforce_allowed_tools
// (Server.cpp) checks a spawned session's own role against its profile's
// allowedTools on every tools/call, additive-only (empty/unset = full
// trust, unchanged from before that task). The check is granular by TOOL
// NAME only — there is no per-action (e.g. `work` action="propose" vs
// "update") filtering, so a profile that needs one action of a grouped
// tool but not another must simply omit that tool entirely.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // v73
    // ("the older solution feels much more
    // robust. bit flags are clearly the direction to take"): named bits
    // for AgentProfileRow/Draft/Update::capability_flags. Unlike can_
    // delegate/can_notify_users/enable_permission_prompts/can_build_
    // primary_checkout above (each its own bespoke boolean column), any
    // NEW per-role capability from here on claims one bit here instead --
    // one INTEGER column, checked with a bitwise AND against the named
    // constant, rather than a fresh ALTER TABLE per capability. Combine
    // with bitwise OR when a profile needs more than one bit set.
    enum AgentProfileCapability : std::int64_t
    {
        // Lets orchestrator(action="transcript") (ToolsOrchestrator.cpp's
        // require_transcript_readable) read ANY session's transcript --
        // not just a root session's (parentSessionId null) or one inside
        // the caller's own delegation subtree, the two ways every caller
        // already has regardless of this bit. Strictly read-only: never
        // exempts send/wait/stop/delete from their own subtree-only rule
        // (require_target_in_own_subtree), and never applies to the
        // dashboard's own GET /api/agent-sessions/:id/transcript route,
        // which authenticates a human/admin principal, not an agent
        // session, and already shows any session to any authenticated
        // principal (see that route's own comment).
        kCapabilityReadAllTranscripts = 1 << 0,

        // Lets orchestrator(action="processes")
        // (ToolsOrchestrator.cpp's require_process_view_allowed) read the
        // process tracker — per-session Job Object snapshots and the
        // whole-machine process list with command lines. Strictly
        // read-only: grants no kill/stop reach of any kind. A lead profile
        // (can_delegate=true) passes that gate without this bit; this bit is
        // how a non-delegating role (a Verifier) is granted the view —
        // capability-based, never a role-name match. Default 0 everywhere.
        kCapabilityViewProcesses = 1 << 1,

        // Marks an OBSERVER
        // role -- a lead (Chief/Overseer) that mostly reads the board and
        // waits. The daemon's context-rotation pass (ContextRotation.hpp)
        // may act on an observer at ANY rest point (idle between turns, or
        // parked inside orchestrator(action="wait")); a profile without
        // this bit is acted on only at a task boundary (it has reported
        // and is idle between turns), and never while parked in a wait.
        // Either way nothing happens unless context_mode (below) is
        // "rotate" or "compact". Default 0 everywhere; v84 backfills it
        // onto can_delegate=1 profiles together with mode "rotate"
        // (Schema.cpp's own v84 comment).
        kCapabilityContextObserver = 1 << 2,

        // The mirror of the policy bit
        // kPolicyCapLaunchMetered (RolePolicyStore.hpp), at the same
        // position -- may this role's sessions launch a variant on a
        // metered (API-billed) endpoint. Default 0 everywhere
        // (v118 seeds nobody); `--edit-agent-profile
        // --can-launch-metered`, `canLaunchMetered` on the profile routes.
        kCapabilityLaunchMetered = 1 << 11,
    };

    // agent_profile.context_mode's
    // three values, and the store's accepted threshold range.
    inline constexpr std::string_view kContextModeOff = "off";
    inline constexpr std::string_view kContextModeRotate = "rotate";
    inline constexpr std::string_view kContextModeCompact = "compact";
    inline constexpr std::int64_t kDefaultContextThresholdTokens = 300000;
    inline constexpr std::int64_t kMinContextThresholdTokens = 20000;
    inline constexpr std::int64_t kMaxContextThresholdTokens = 2000000;

    [[nodiscard]] inline bool is_valid_context_mode(std::string_view mode)
    {
        return mode == kContextModeOff || mode == kContextModeRotate || mode == kContextModeCompact;
    }

    // How long one run of a lead lasts.
    // 0 disables each one. Past a cap (or idle that long) the daemon asks a lead
    // for its handoff at the next safe point and puts it to sleep
    // (ContextRotation.hpp). Live values, not revision-pinned: a cap is a
    // resource limit, so an edit reaches running sessions at once. The tokens
    // cap is weighted: W = in + 2*cache_create + 0.1*cache_read + 5*out.
    inline constexpr std::int64_t kDefaultRunMaxTurns = 40;
    inline constexpr std::int64_t kDefaultRunMaxMinutes = 60;
    inline constexpr std::int64_t kDefaultRunMaxTokensW = 0;
    inline constexpr std::int64_t kDefaultIdleSleepMinutes = 20;
    inline constexpr std::int64_t kMaxRunMaxTurns = 100000;
    inline constexpr std::int64_t kMaxRunMaxMinutes = 43200; // 30 days, idle_sleep_minutes too
    inline constexpr std::int64_t kMaxRunMaxTokensW = 1000000000000;

    struct AgentProfileRow
    {
        std::string profile_id;
        std::int64_t workspace_id = 0;
        std::string name;
        std::string role;
        std::string endpoint_id;          // empty = ambient default (no endpoint override)
        std::string model;
        std::string effort;
        std::string permission_mode;
        std::string system_prompt_append; // empty = none
        std::string allowed_tools_json;   // empty = unrestricted; a raw JSON array string otherwise (Storage stays JSON-free)
        // v53: false for every profile unless
        // explicitly set — a session launched under a can_delegate=true
        // profile is exempt from orchestrator(action="launch")'s own
        // "already has an incoming spawned_by link" depth refusal
        // (ToolsOrchestrator.cpp), letting it launch workers of its own
        // despite itself being a launched (depth-1) session. Everything
        // else (the 8-concurrent-children cap, every other launch rule)
        // still applies unchanged.
        bool can_delegate = false;
        // v54: false for every
        // profile unless explicitly set -- gates session(action="notify")
        // (ToolsMemory.cpp) the same way can_delegate just above gates
        // orchestrator(action="launch")'s depth exemption: a spawned
        // session's OWN resolved role is looked up against this table by
        // name, and only a profile with can_notify_users = 1 may raise a
        // real "I'm waiting on you" notification about itself. Follows
        // the allowed_tools_json enforcement precedent for
        // the SHAPE of the gate (a per-profile capability flag, checked
        // against the caller's own resolved role at call time), not its
        // mechanism (allowed_tools_json restricts which tools are
        // reachable at dispatch; this is a single boolean one handler
        // reads directly).
        bool can_notify_users = false;
        // v58: 0-5, DEFAULT 0 -- the per-profile ceiling
        // on delegation depth (0 = no delegation allowed).
        // NOT yet consulted by ToolsOrchestrator.cpp's own
        // depth-exemption check as of this field's introduction --
        // can_delegate just above is still that check's live gate;
        // wiring this column into the actual walk (and deciding whether
        // can_delegate then becomes redundant) is a separate piece of
        // work (the depth model), not this store's. Range (0-5) is
        // validated at create/update time, same as every other field
        // this store rejects malformed input for.
        std::int64_t max_delegation_depth = 0;
        // v63 (opt-in per profile, default off; a human can override it
        // from the board): false for
        // every profile unless explicitly set -- ToolsOrchestrator.cpp's
        // own orchestrator(action="launch") resolves this from the
        // CALLER-NAMED profile and threads it into Orchestrator::
        // build_claude_command_line exactly as ApiRoutes.cpp's dashboard
        // spawn route already does for its own `enablePermissionPrompts`
        // body field -- appends --permission-prompt-tool
        // mcp__kaarne__permission_prompt so a real "ask" rule match
        // surfaces a pending request on the dashboard instead of the
        // silent denial. The seeded
        // Implementer/Verifier/Overseer/Chief profiles all keep this
        // false; an explicit `enablePermissionPrompts` launch argument
        // may override whichever way the resolved profile says.
        bool enable_permission_prompts = false;
        // v69: false for every profile unless explicitly
        // set, including the seeded Chief/Overseer profiles -- no
        // exception baked in by name. ToolsBuild.cpp's own build tool
        // refuses building the primary checkout (KAARNE_PROJECT_ROOT)
        // unconditionally for every caller UNLESS the calling session's
        // own resolved roster profile (agent_session.role, looked up
        // against this table by name -- the same resolution can_delegate/
        // max_delegation_depth already use in ToolsOrchestrator.cpp) has
        // this flag true. The bare operator (no owning session, so no
        // profile to resolve at all) can never satisfy this -- its
        // refusal stays unconditional regardless of this column.
        bool can_build_primary_checkout = false;
        // See the
        // AgentProfileCapability enum just above this struct for the
        // named bits and the full reasoning. 0 for every profile unless
        // explicitly set, same "no exceptions baked in by name" default
        // can_build_primary_checkout's own comment documents.
        std::int64_t capability_flags = 0;
        // What the daemon does once a
        // session running under this profile has more than
        // context_threshold_tokens of context (agent_session.
        // usage_context_tokens, v82) and is at a safe point: "off" (the
        // default -- nothing), "rotate" (handoff note, then a fresh
        // successor session), or "compact" (`/compact` in place, falling
        // back to rotate when that does not bring it under the
        // threshold). See ContextRotation.hpp for the whole policy.
        std::string context_mode = std::string(kContextModeOff);
        std::int64_t context_threshold_tokens = kDefaultContextThresholdTokens;
        // The brief ref
        // launch/handoff apply when no briefRef argument is given; empty =
        // none (NULL in the column). Validity against the brief registry is
        // the caller's job (AdminCli / the roster route), not the store's.
        std::string default_brief_ref;
        // The profile's
        // default instruction mode ("replace" legacy | "append"); an explicit
        // launch instructionMode overrides it.
        std::string instruction_mode = "replace";
        // The harness this
        // profile launches under ("claude_code" | "codex"); empty = NULL =
        // inherit the instance default harness. A per-launch harness
        // argument overrides it.
        std::string harness;
        std::int64_t run_max_turns = kDefaultRunMaxTurns;           // v126
        std::int64_t run_max_minutes = kDefaultRunMaxMinutes;       // v126
        std::int64_t run_max_tokens_w = kDefaultRunMaxTokensW;      // v126
        std::int64_t idle_sleep_minutes = kDefaultIdleSleepMinutes; // v126
        std::optional<std::int64_t> author_id;
        std::string created_at;
        std::string updated_at;
    };

    struct AgentProfileDraft
    {
        std::string name;
        std::string role;
        std::string endpoint_id;
        std::string model;
        std::string effort;
        std::string permission_mode;
        std::string system_prompt_append;
        std::string allowed_tools_json;
        bool can_delegate = false;
        bool can_notify_users = false;
        std::int64_t max_delegation_depth = 0;
        bool enable_permission_prompts = false;
        bool can_build_primary_checkout = false;
        std::int64_t capability_flags = 0;
        std::string context_mode = std::string(kContextModeOff);                // v84
        std::int64_t context_threshold_tokens = kDefaultContextThresholdTokens; // v84
        std::string default_brief_ref;                                          // v88
        std::string instruction_mode = "replace";                               // v90
        std::string harness;                                                    // v92 (empty = inherit)
        std::int64_t run_max_turns = kDefaultRunMaxTurns;                       // v126
        std::int64_t run_max_minutes = kDefaultRunMaxMinutes;                   // v126
        std::int64_t run_max_tokens_w = kDefaultRunMaxTokensW;                  // v126
        std::int64_t idle_sleep_minutes = kDefaultIdleSleepMinutes;             // v126
    };

    // Sparse update — nullopt fields are left untouched, same convention
    // as EndpointStore.hpp's own EndpointUpdate. An explicit empty string
    // DOES clear a field (e.g. unsetting endpoint_id back to ambient),
    // same "present-but-empty means clear" reading every other draft/
    // update pair in this codebase already gives optional text columns.
    struct AgentProfileUpdate
    {
        std::optional<std::string> name;
        std::optional<std::string> role;
        std::optional<std::string> endpoint_id;
        std::optional<std::string> model;
        std::optional<std::string> effort;
        std::optional<std::string> permission_mode;
        std::optional<std::string> system_prompt_append;
        std::optional<std::string> allowed_tools_json;
        std::optional<bool> can_delegate;
        std::optional<bool> can_notify_users;
        std::optional<std::int64_t> max_delegation_depth;
        std::optional<bool> enable_permission_prompts;
        std::optional<bool> can_build_primary_checkout;
        std::optional<std::int64_t> capability_flags;
        std::optional<std::string> context_mode;               // v84
        std::optional<std::int64_t> context_threshold_tokens; // v84
        std::optional<std::string> default_brief_ref;         // v88 (empty string clears)
        std::optional<std::string> instruction_mode;          // v90
        std::optional<std::string> harness;                   // v92 (empty string clears -> inherit)
        std::optional<std::int64_t> run_max_turns;            // v126
        std::optional<std::int64_t> run_max_minutes;          // v126
        std::optional<std::int64_t> run_max_tokens_w;         // v126
        std::optional<std::int64_t> idle_sleep_minutes;       // v126
        // Who made the edit -- recorded as the author of the policy / variant revision it writes.
        std::optional<std::int64_t> author_id;
    };

    struct AgentProfileProvenance
    {
        std::optional<std::int64_t> author_id;
    };

    // Newest-first is not this table's own convention (there's no
    // "recency" a roster cares about) — ordered by name, same as
    // list_endpoint_presets' own label ordering, so the roster UI and
    // `orchestrator(action="roster")` both read a stable, human-scannable
    // list.
    [[nodiscard]] std::expected<std::vector<AgentProfileRow>, Error> list_agent_profiles(Database& db, std::int64_t workspace_id);

    // nullopt = no such profile in this workspace — same "not found, not
    // leaked" shape as every other by-id lookup in this codebase.
    [[nodiscard]] std::expected<std::optional<AgentProfileRow>, Error> get_agent_profile(
        Database& db, std::string_view profile_id, std::int64_t workspace_id);

    // launch(role="verifier")'s own resolver — case-sensitive exact match
    // on (workspace_id, name), the schema's own UNIQUE constraint. nullopt
    // (not an Error) for no match: "this role isn't on the roster" is an
    // ordinary, expected outcome for a caller to handle, not a failure.
    [[nodiscard]] std::expected<std::optional<AgentProfileRow>, Error> find_agent_profile_by_name(
        Database& db, std::int64_t workspace_id, std::string_view name);

    // Refuses (Error) an empty name/role, an `endpoint_id` that doesn't
    // resolve to a real endpoint, or a name already used by another
    // profile in the same workspace (the schema's own UNIQUE(workspace_id,
    // name), surfaced as a caller-facing Error rather than a raw SQLite
    // constraint message). Returns the minted profile_id.
    [[nodiscard]] std::expected<std::string, Error> create_agent_profile(
        Database& db, std::int64_t workspace_id, const AgentProfileDraft& draft, const AgentProfileProvenance& provenance);

    // false (not an Error) for an unknown profile_id, or one that belongs
    // to a DIFFERENT workspace than named — same "not found" answer
    // either way, so a guessed id from elsewhere can't be used to probe
    // for its existence. Same field-level validation as create (non-empty
    // name/role if given, endpoint_id must resolve, name uniqueness)
    // whenever those fields are present in the update.
    [[nodiscard]] std::expected<bool, Error> update_agent_profile(
        Database& db, std::string_view profile_id, std::int64_t workspace_id, const AgentProfileUpdate& update);

    // false (not an Error) for an unknown profile_id, or a cross-workspace
    // one — same convention as update_agent_profile above.
    [[nodiscard]] std::expected<bool, Error> delete_agent_profile(
        Database& db, std::string_view profile_id, std::int64_t workspace_id);

    // One running lead with at least one run cap on, what
    // it has used so far, and its caps. Leads only (the observer capability):
    // nothing wakes a sleeping worker, so its lead would wait on it forever. A
    // session that could never sleep is left out (no harness conversation id
    // yet, a remote runner), as is one with a sleep already requested. Through
    // the session's launch binding, the way list_context_rotation_candidates
    // is; the caps come from that variant's mirror profile. A lead bound to a chart
    // node is listed whatever its profile says: the node's run{}
    // can switch on a cap the profile has off, and only the chart can say.
    struct BoundedRunCandidate
    {
        std::string session_id;
        std::int64_t report_seq = 0;
        std::int64_t turn_count = 0;
        std::int64_t usage_turns = 0;
        std::int64_t input_tokens = 0;
        std::int64_t cache_creation_tokens = 0;
        std::int64_t cache_read_tokens = 0;
        std::int64_t output_tokens = 0;
        std::int64_t run_max_turns = 0;
        std::int64_t run_max_minutes = 0;
        std::int64_t run_max_tokens_w = 0;
        std::int64_t idle_sleep_minutes = 0;
        std::optional<std::int64_t> org_chart_id; // nullopt = no chart binding
        std::string org_node;                     // "" = none
    };
    [[nodiscard]] std::expected<std::vector<BoundedRunCandidate>, Error> list_bounded_run_candidates(Database& db);
} // namespace kaarne::Storage
