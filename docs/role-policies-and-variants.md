# Role policies and execution variants

Schema v98. One Settings page and the metered-launch guard add schema v118 (the metered grant column) and v119 (the endpoint's daily token budget): the role-owned routes, the guard and the budget.

A **role policy** says what a role may do: tools, instructions, delegation, the lesser capability bits and a permission ceiling. An **execution variant** says who performs it: harness, endpoint, model, effort and permission mode. Every session is bound at launch to one immutable `(policy revision, variant revision)`. Every gate reads that binding. No gate looks a profile up by name any more.

## What a role owns, what a variant owns

| | Role (policy), the P fields | Variant, the V fields |
|---|---|---|
| Says | what the role may do and is told | who performs it and how |
| Fields | `category`, `systemPromptAppend`, `allowedTools`, `maxDelegationDepth`, `defaultBriefRef`, `capabilities` (the seven lesser bits below), the permission ceiling | `variantKey`, `label`, `harness`, `model`, `effort`, `permissionMode`, `endpointId`, `instructionMode`, `enablePermissionPrompts`, `contextMode`, `contextThresholdTokens`; flags `enabled`, `approved`, `isDefault` |
| Written by | `PATCH …/role-policies/:key` (all but the ceiling); the `set-ceiling` action | `POST`/`PATCH`/`DELETE …/role-policies/:key/variants[/:vkey]`; the `enable`, `disable`, `set-default` actions |
| One change writes | one policy revision | one variant revision |
| Gate bits | from the code table, by policy key (below) | none; the harness check only |

`agent_profile` is a derived mirror of the two (see "The `agent_profile` mirror is DEPRECATED"). [RolePolicyStore.hpp `RolePolicyPatch`](../src/kaarne/Storage/RolePolicyStore.hpp#L351), [RoleBinding.cpp `add_policy_fields`](../src/kaarne/Mcp/RoleBinding.cpp#L865)

## What the owner sees and does

- **The roster profile is a derived mirror (DEPRECATED).** The write side is the role routes below; the profile routes keep working. Details in "The `agent_profile` mirror is DEPRECATED".
  - Each profile mirrors one variant (`label` = the profile name).
  - Its policy is created from the profile; the key is the slug of the name.
  - The exact names `Chief`, `Overseer` and `Verifier` get the reserved keys `chief`, `overseer` and `verifier`. Any other spelling gets a suffixed key.
  - A profile edit writes a new revision. Running sessions keep theirs.
- **`GET /api/workspaces/:slug/role-policies`** lists every policy with its variants. For each variant it shows availability and, when unavailable, the launch resolver's own reason.
- **`POST /api/workspaces/:slug/role-policies/:key/actions`** is admin only:
  - `{"action":"attach","label":"Codex Verifier","variantKey":"codex"}`: folds that roster entry into this policy as variant `codex`.
    - It is refused unless `kaarne --check-profile-parity <ws> Verifier "Codex Verifier"` finds no difference.
    - The variant arrives disabled.
  - `{"action":"enable"|"disable","variant":"codex"}`: enable re-checks the protection parity rule, below. Enabling counts as the approval.
  - `{"action":"set-default","variant":"codex"}`: sets the workspace default variant of the policy. A variant on a metered endpoint is refused (409, text in "Metered launches").
  - `{"action":"set-ceiling","ceiling":"read_only|ask|accept_edits|unrestricted"}`: writes a new policy revision.
  - `{"action":"apply-to-running"}`: re-pins every running session of the policy to its current revisions.
  - `{"action":"share","role":"Senior Investigator"}`: that role (a policy key, or an exact display name) shares THIS policy from now on. See "Shared policies" below.
  - `{"action":"unshare"}` on a role that shares a policy, or `{"action":"unshare","role":"..."}` on the shared policy's key: the role owns its copy again.
  - Every action answers `{"ok":true,"policies":[...]}` (the GET shape), except apply-to-running. A refusal is 409 with the reason.
- **Create and edit a variant in its role (admin only).** The harness is an explicit field, never inherited:
  - `POST /api/workspaces/:slug/role-policies/:key/variants` with `{"variantKey","harness","model"?,"effort"?,"permissionMode"?,"endpointId"?,"instructionMode"?,"copyFrom"?}`. `harness` is required (`claude_code` or `codex`).
    - One transaction. The variant arrives disabled and unapproved; enabling it is the approval. No throwaway policy, no attach.
    - The label is derived: `<Role display> · <key>`, with ` (<policy key>)` or ` (n)` appended when another profile already has it. The hidden roster entry (profile) is kept, named by that label, so launch by label, `--edit-agent-profile` and the legacy alias keep working.
    - `copyFrom` is a variant id, or a variant key of the same role. Within the same harness family it copies model, effort, permission mode, endpoint, instruction mode and (where the new harness has the capability) permission prompts and the rotate/compact context mode. Across families it copies the instruction mode only.
    - Answers 201 `{"ok","variantId","profileId","label","variantKey","carried","policies"}`.
  - `PATCH /api/workspaces/:slug/role-policies/:key/variants/:vkey` with any of `{"harness","model","effort","permissionMode","endpointId"}`: a new variant revision through the same profile sync as a profile edit. Switching to a harness that lacks the permission-prompt bridge or the context mode's capability clears those switches (`cleared` names them). The key cannot change.
  - Both run the same check before anything is written, and the launch resolver repeats the Claude half before it spawns: the harness is known and enabled on this instance (the refusal names the instance gate); the effort fits the harness; `codex` + a Claude model is refused; `claude_code` with no endpoint + a model the cached Codex catalogue lists is refused. `claude_code` with an endpoint accepts any model (BYOK). A refusal is 409 with the reason.
  - Each GET variant row also carries `profileId` and `harnessExplicit` (false = the revision stores no harness and inherits the instance default).
- **Every GET row carries `policyRef`:** `{"policyKey": <the shared policy's key>, "sharedWith": [{"displayName", "policyKey"}, ...]}`. `sharedWith` lists the other roles that share it. An unshared role shows its own key and `[]`.
- **The role owns its P fields (admin only).** A store refusal is 409 with its text verbatim; a malformed field is 400 `bad_request`; an unknown workspace or role is 404.
  - `PATCH /api/workspaces/:slug/role-policies/:key` with any of `{"systemPromptAppend","allowedTools","capabilities","maxDelegationDepth","defaultBriefRef","category"}`:
    - `systemPromptAppend` and `defaultBriefRef` take a string, or `null` to clear. `allowedTools` takes an array of tool names, or `null` for unrestricted.
    - `capabilities` is an object of booleans over the seven lesser bits below. A key that is not one of them is a 400 naming the valid ones; the gate bits have no name here.
    - `maxDelegationDepth` is an integer 0 to 5 (409 `maxDelegationDepth must be between 0 and 5`). `category` cannot be empty (409 `category cannot be empty`).
    - `systemPromptAppend` is macro-linted exactly as the profile route lints it: a refusal is 400 and nothing is saved; warnings come back in `warnings`.
    - ONE new policy revision, whatever the number of fields. The permission ceiling is carried forward (the `set-ceiling` action changes it). The mirror profiles are refreshed from the new revision, and a shared policy reaches its whole group (see "Shared policies"). When no field changes, no revision is written.
    - Answers `{"ok":true,"changed":<bool>,"policyRevision":<n>,"policies":[...]}`.
  - `POST /api/workspaces/:slug/role-policies` is "+ New role": `{"displayName","harness", "category"?,"variantKey"?,"model"?,"effort"?,"permissionMode"?,"endpointId"?,"instructionMode"?,"enablePermissionPrompts"?,"contextMode"?,"contextThresholdTokens"?}`.
    - `displayName` and `harness` are required (400 `displayName is required.`; 400 `harness is required (claude_code or codex): a new role's first variant never inherits the instance default.`). An empty `category` means the policy key; an empty `variantKey` means `claude` or `codex` by harness.
    - One transaction: the policy (revision 1), its first variant (disabled, unapproved; enabling is the approval) and the mirror profile. Any refusal rolls all of it back.
    - The first variant becomes the role's default, **unless its endpoint is metered**: a metered variant is never a default (C-2).
    - Answers 201 `{"ok","policyKey","policyId","variantId","variantKey","profileId","label","policies"}`.
  - `DELETE /api/workspaces/:slug/role-policies/:key/variants/:vkey` retires one variant (its revisions stay for the sessions bound to them; its mirror profile is deleted). Refused with 409 for the role's last live variant (`variant "<label>" is the last live variant of role "<key>" -- a role keeps at least one; add another variant before retiring this one`) and for a variant with running sessions (`variant "<label>" has <n> running session(s): <ids> -- it can be retired once they have exited`). Unknown variant: 404.
  - `POST …/variants` and `PATCH …/variants/:vkey` also take `instructionMode`, `enablePermissionPrompts`, `contextMode` and `contextThresholdTokens`. Setting a prompts or context switch the (effective) harness has no capability for clears it and names it in `cleared`.
  - [ApiRoutes.cpp `PATCH …/role-policies/:key`](../src/kaarne/Mcp/ApiRoutes.cpp#L31785), [ApiRoutes.cpp `POST …/role-policies`](../src/kaarne/Mcp/ApiRoutes.cpp#L31957), [ApiRoutes.cpp `DELETE …/variants/:vkey`](../src/kaarne/Mcp/ApiRoutes.cpp#L32050), [RolePolicyStore.cpp `update_role_policy`](../src/kaarne/Storage/RolePolicyStore.cpp#L1798), [RolePolicyStore.cpp `create_role_policy`](../src/kaarne/Storage/RolePolicyStore.cpp#L1893), [RolePolicyStore.cpp `retire_variant_in_policy`](../src/kaarne/Storage/RolePolicyStore.cpp#L1991)
- **What the GET rows carry now.** `GET …/role-policies` (and every answer's `policies` array) adds, per role row: `systemPromptAppend`, `allowedTools`, `capabilities` (the seven booleans), `maxDelegationDepth`, `defaultBriefRef` (each `null` when unset), `canLaunchMetered` and `permissionCeiling`. Per variant row it adds `metered`, `instructionMode`, `enablePermissionPrompts`, `contextMode`, `contextThresholdTokens` and `gateCapabilityNames` (the decoded gate mask). `metered` and `canLaunchMetered` are on the MCP roster too; the other new fields are HTTP only (the MCP roster shape is unchanged). A caller that sends `X-Kaarne-Caller-Session` sees that session's own metered refusal in each variant's `unavailableReasons`; a human is the approval and sees none. [RoleBinding.cpp `policy_roster_json`](../src/kaarne/Mcp/RoleBinding.cpp#L896), [ApiRoutes.cpp `GET …/role-policies`](../src/kaarne/Mcp/ApiRoutes.cpp#L31511)
- **`kaarne --check-profile-parity <workspace> <A> <B>`** compares every policy field. It exits 0 when they match, 2 on a difference (each one printed) and 1 on an error.

## What a lead does

- **`orchestrator(action="launch", role="verifier", variant="codex")`** means "use Codex to verify". It never takes a raw model or credential.
- **`role`** can be a roster name, which picks that exact variant, or a policy key.
- **Variant selection order:** `variant` (explicit human direction), then a roster name, then the origin task's `preferredVariant` (set with `work(action="update", preferredVariant=...)`), then the policy's workspace default.
- **`harness` with a role** means that policy's variant on that harness.
- **Refusals happen before spawn and never fall back.** A disabled, unapproved or unavailable variant is refused with the reason.
- **Harness capabilities are checked pre-spawn too.** `resolve_launch_binding` refuses, naming the harness and the field, an `effort` on a harness that does not pass one (codex: `--effort` is a Claude CLI flag), and `enablePermissionPrompts` on a harness with no approval bridge (codex: the adapter answers approvals itself; the `permission_prompt` bridge is Claude-only). The effective value is checked: an explicit launch `enablePermissionPrompts` (either direction) or the HTTP launch's raw `effort` wins over the variant's own. The roster dry run reports the same reason as `unavailableReasons`. The capability test lives in code (`harness_supports_effort`, `harness_has_approval_bridge`, keyed on the harness family), not in the harness registry.
- **`orchestrator(action="broadcast")`** filters by `role` (the exact variant label: `"Verifier"` does not reach `"Codex Verifier"`), `policy` (the policy key: reaches every variant bound to it), `origin` and `sessionIds` (exactly those sessions, never the caller unless listed). All given filters must match.
- **`handoff`/`fanout`** take `variant`. **`vote`** takes `roles:["verifier/codex"]`.
- **The launch response**, `get` and `sessions` carry the `binding` and `policyVariant` (for example `verifier/codex`).

## Prompt proposals: who filed it

An agent proposes a prompt change through `POST /internal/role-policies/:slug/:key/prompt/proposals`. A person proposes through `POST /api/workspaces/:slug/role-policies/:key/prompt/proposals`.

- **What the internal route proves.** The caller holds this daemon's proxy token, so it is one of the daemon's own spawned descendants. The `X-Kaarne-Caller-Session` it names exists, is `running` and belongs to `:slug`'s workspace. Otherwise the route refuses with 403 and files nothing.
- **What it cannot prove: which session sent the request.** Every descendant holds the same proxy token. The session id comes from the caller's own `KAARNE_AGENT_SESSION_ID`, sent as a header, so it is a claim. A descendant can name another running session of the same workspace.
  - The same is true of every `/internal` route (see [RegistryProxyClient.hpp](../src/kaarne/Orchestrator/RegistryProxyClient.hpp)).
  - The agent-host `host_token` is per-session, but it never reaches the agent's environment, so it cannot be presented.
- **So the author is labelled, not trusted.** Every proposal view carries `proposedBySessionVerified`:
  - `false` whenever `proposedBySession` is set;
  - `null` when no session was named (a person's proposal, whose `proposedByPrincipal` is a proven bearer-token principal).
  - The views are the internal route's 201, `GET …/prompt/proposals` and the apply/reject answers.
  - It is never `true` today. The dashboard shows such an author as "session … (claimed, unverified)".
- **Why this is attribution, not an apply bypass.** A proposal is only `pending`. Applying or rejecting it needs a human Maintainer: `/api/*` refuses the daemon token, and a request carrying `X-Kaarne-Caller-Session` is refused 403. A wrong author can mislead the reviewer but cannot change a policy.
- **Deferred.** A per-session proven identity (option A: a per-session caller token, hashed on the session row and checked on `/internal` routes) is left to a later lane. So is a peer-process/Job Object check (option B). Either would cover report, send, claim and gate attestation too, which share the same claim.
- [ApiRoutes.cpp `proposal_json`](../src/kaarne/Mcp/ApiRoutes.cpp#L33493), [ApiRoutes.cpp `agent_session_in`](../src/kaarne/Mcp/ApiRoutes.cpp#L34042)

## Authority

- **Gate bits are code only** (`src/kaarne/Orchestrator/PolicyGates.hpp`):
  - Close, merge, primary-write, interrupt, message-users and lane ownership come from a table keyed on the **policy key** alone (role capabilities are keyed by policy). Every variant of a policy carries the same bits: an Overseer · codex may `lane_create` / `lane_close` and do everything else an Overseer may.
  - The one variant-specific rule is kept as an explicit harness check (`harness_enforced_capabilities`), not a missing capability: a non-Claude-family session never exercises the primary-write, ff-merge and gated-close bits, so a Codex Verifier stays non-merging.
- **Data grants only the lesser bits:** delegate, notify the user, build the primary checkout, read all transcripts, view processes, context observer and, launch metered (below).

| `capabilities` key | Bit | Meaning |
|---|---|---|
| `readAllTranscripts` | `1<<0` | read any session's transcript |
| `viewProcesses` | `1<<1` | see the process list |
| `contextObserver` | `1<<2` | the context observer |
| `delegate` | `1<<8` | launch sessions |
| `notifyUsers` | `1<<9` | notify the user |
| `buildPrimaryCheckout` | `1<<10` | build the primary checkout |
| `launchMetered` | `1<<11` | `can_launch_metered`: launch a variant on a metered endpoint. Default off for every role; v118 seeds nobody |

  The same bit reads `canLaunchMetered` on the roster row and on the profile routes, and `--can-launch-metered on|off` on `kaarne --add-agent-profile` and `--edit-agent-profile`. [RolePolicyStore.hpp `PolicyCapability`](../src/kaarne/Storage/RolePolicyStore.hpp#L51), [RolePolicyStore.hpp `kPolicyCapLaunchMetered`](../src/kaarne/Storage/RolePolicyStore.hpp#L66), [AdminCli.cpp `--can-launch-metered` (add)](../src/kaarne/AdminCli.cpp#L787), [AdminCli.cpp `--can-launch-metered` (edit)](../src/kaarne/AdminCli.cpp#L1022)
- **The REPORT-GATE applies to every variant of a verifier-like policy.** A Codex reviewer's `done` must prove a merge, which it cannot do, so it is downgraded.
- **Protection parity:** a variant that exercises gate bits on the primary checkout can only be enabled or launched on a harness that has recorded protection parity for the platform (a non-Claude family never exercises those bits, so Codex variants are not held to it) (`HarnessInfo::protection_parity_platforms`). Today that is Claude on Windows and Linux.
- **Fail-closed:** a session whose binding cannot be resolved is refused every tool. Its resume or respawn is refused, and its `done` report is downgraded. Pre-v98 rows resolve through the frozen `legacy_role_alias`.
- **Guard hooks** read `KAARNE_AGENT_CAPS`, the daemon-computed bits. `/internal/gate-attestations` re-checks the merge bit on the daemon side.
- **The guard env is appended last.** The HTTP launch (`POST /api/agent-sessions`) and every respawn or resume add `KAARNE_AGENT_ROLE`, `KAARNE_AGENT_POLICY` and `KAARNE_AGENT_CAPS` after the harness recipe and the endpoint env. They first remove any earlier entry with those names (`append_guard_env`). A credential recipe can no longer drop them, and an endpoint's `extra_env` can no longer set them.

## Metered launches

An endpoint is **metered** when a launch on it bills an API credential: it has a non-empty base URL and is not one that runs without a secret (`ollama`, `llama_server`, any `ollama-native` protocol). No base URL means the machine's own login, which is never metered. One rule, `endpoint_is_metered`, feeds the guard, the endpoint row's `metered` and the badges, so they cannot disagree (see [endpoints-and-credentials.md](endpoints-and-credentials.md#metered-endpoints)). [EndpointStore.cpp `endpoint_is_metered`](../src/kaarne/Storage/EndpointStore.cpp#L289)

- **The guard.** `resolve_launch_binding` looks at the endpoint of the chosen variant's current revision. If it is metered:
  - a launch with no launching session (the dashboard `POST /api/agent-sessions` as a principal, or the bare operator) is the owner's own approval and records the grant `admin`;
  - a launch by an agent session needs that session's own bound policy revision to hold `can_launch_metered`, and records `policy:<key>@<revision>`;
  - a launcher with no resolved role policy is refused (fail closed).
  - It runs before anything is spawned and never falls back to another variant. `handoff`, `fanout`, `vote` and context rotation go through the same handler, with the calling session as launcher. An `X-Kaarne-Caller-Session` header on the HTTP launch can only tighten the check, never loosen it.
  - [RoleBinding.cpp `resolve_launch_binding` metered branch](../src/kaarne/Mcp/RoleBinding.cpp#L612), [ApiRoutes.cpp HTTP launch (`launcher_session_id`)](../src/kaarne/Mcp/ApiRoutes.cpp#L11017), [ToolsOrchestrator.cpp MCP launch (`launcher_session_id`)](../src/kaarne/Mcp/Tools/ToolsOrchestrator.cpp#L5264)
- **Re-spawn re-checks the grant recorded at birth** (`agent_session.metered_grant`): resume, interrupt-respawn and context rotation. `admin` stands. `policy:<key>@<rev>` re-reads that policy's **current** revision, so unticking the bit stops its sessions from re-spawning. An empty grant stands only while the binding is not metered now; a role-bound session whose binding has since become metered (an endpoint re-classified, a variant moved onto one) is refused. A running process is never touched. [RoleBinding.cpp `recheck_metered_grant`](../src/kaarne/Mcp/RoleBinding.cpp#L168), [ApiRoutes.cpp `resolve_endpoint_respawn`](../src/kaarne/Mcp/ApiRoutes.cpp#L1617), [ToolsOrchestrator.cpp `rotation_profile_refusal`](../src/kaarne/Mcp/Tools/ToolsOrchestrator.cpp#L13161)
- **Never a default, never a preference.** `set-default` refuses a metered variant, a new role's first variant is not made the default when metered, and `preferredVariant` refuses a key that names one. A metered variant is only launched when someone names it. [RolePolicyStore.cpp `set_default_variant`](../src/kaarne/Storage/RolePolicyStore.cpp#L1170), [RolePolicyStore.cpp `create_role_policy` default](../src/kaarne/Storage/RolePolicyStore.cpp#L1966), [RolePolicyStore.cpp `check_task_preferred_variant`](../src/kaarne/Storage/RolePolicyStore.cpp#L2487)

### The refusals

A launch or re-spawn refusal is `HEAD` + why + `TAIL`:

- `HEAD` = `execution variant "<variant label>" runs on metered endpoint "<endpoint label>" (API-billed); `. On a re-spawn there is no variant in hand, so `<variant label>` is the session's recorded `role` (its session id when the role is empty).
- `TAIL` = ` — an owner grants it on the role card, or launches from the dashboard (no fallback)`

| When | Why (between HEAD and TAIL) |
|---|---|
| Launcher has no resolved role policy | `the launching session "<session id>" has no resolved role policy (<reason>), so it cannot hold can_launch_metered`. `<reason>` is `its role binding cannot be resolved` (or the launcher's own unresolved reason), or `it was launched with no role` |
| Launcher's policy lacks the bit (launch, or re-spawn once the bit is gone) | `the launching session's policy "<key>" does not hold can_launch_metered` |
| Re-spawn: the grant's policy was deleted | `the launching session's policy "<key>" no longer exists, so it does not hold can_launch_metered` |
| Re-spawn: no grant, binding metered now | `the session predates its endpoint's metered classification, so it holds no metered grant to re-spawn under` |
| Re-spawn: grant text unreadable | `its recorded grant "<grant>" cannot be read, so it cannot be re-checked` |

Two refusals do not use `HEAD`/`TAIL`:

| When | Text |
|---|---|
| `set-default` of a metered variant | `variant "<label>" runs on metered endpoint "<endpoint label>" (API-billed) and cannot be the workspace default — pick it explicitly per launch` |
| `preferredVariant` naming a metered key | `preferredVariant "<key>" names a metered (API-billed) execution variant ("<label>" on "<endpoint label>", …) — a task preference never selects a metered variant; launch it explicitly` |

Where each one arrives:

| Surface | Answer |
|---|---|
| `POST /api/agent-sessions` | 400 `bad_request`, the bare text |
| `orchestrator(action="launch")` | invalid-params error, prefixed `orchestrator(action="launch"): ` (every `resolve_launch_binding` refusal carries the request's surface; the HTTP route uses none) |
| `POST /api/agent-sessions/:id/resume` | 409 `conflict`, before the live process is killed |
| Interrupt-respawn | cannot refuse; a context-note transcript row with `phase` `endpoint_metered_denied` is written to the session transcript |
| Context rotation | a launch-binding refusal (the budget) reads `context rotation: <text> -- rotation refused, nothing was launched`; the `recheck_metered_grant` refusals (the table above) are unprefixed: `<text> -- rotation refused, nothing was launched` |
| `set-default`, `PATCH /api/work/tasks/:id {"preferredVariant"}` | 409 `conflict` |
| `work(action="update", preferredVariant=…)` | invalid-params error, prefixed `work: ` |

[RoleBinding.cpp `metered_refusal_head`](../src/kaarne/Mcp/RoleBinding.cpp#L162), [RoleBinding.hpp `kMeteredRefusalTail`](../src/kaarne/Mcp/RoleBinding.hpp#L91), [ApiRoutes.cpp respawn note (`endpoint_metered_denied`)](../src/kaarne/Mcp/ApiRoutes.cpp#L15920-L15922), [ApiRoutes.cpp preferredVariant 409](../src/kaarne/Mcp/ApiRoutes.cpp#L27510)

### What carries it

| Where | Field |
|---|---|
| Role row (GET, MCP roster) | `canLaunchMetered` |
| Variant row (GET, MCP roster) | `metered`: the variant's endpoint is metered |
| Launch response `binding`, `get`/`sessions` `binding` | `metered: true` and `meteredGrant` (`admin` or `policy:<key>@<rev>`), present only on a metered launch |
| Session board row | `endpointMetered`, on a row bound to a live endpoint |
| Endpoint row | `metered` |

[RoleBinding.cpp `launch_binding_json`](../src/kaarne/Mcp/RoleBinding.cpp#L768), [RoleBinding.cpp `session_binding_json`](../src/kaarne/Mcp/RoleBinding.cpp#L797), [RoleBinding.cpp variant `metered`](../src/kaarne/Mcp/RoleBinding.cpp#L963), [RoleBinding.cpp role `canLaunchMetered`](../src/kaarne/Mcp/RoleBinding.cpp#L1025), [AgentSessionJson.cpp `endpointMetered`](../src/kaarne/Mcp/AgentSessionJson.cpp#L355)

### The daily token budget refusal

An endpoint with a `daily_token_budget` adds a second launch and re-spawn refusal, independent of `metered`. It is bare text with no `HEAD`/`TAIL`:

> endpoint "<label>" has used <spent> of its <budget> daily tokens — launch refused until 00:00 UTC or a higher budget

`spent` is today's (UTC) input + output tokens on the endpoint. Surfaces: `POST /api/agent-sessions` 400 (stays 400; only respawn/resume/rotation is 409 endpoint_budget_denied); `orchestrator(action="launch")` invalid-params, prefixed `orchestrator(action="launch"): `; context rotation, `context rotation: <text> -- rotation refused, nothing was launched`; resume 409 before the live process is killed; interrupt-respawn a context-note transcript row with `phase` `endpoint_budget_denied`. The budget field, the row's `spendToday`, what counts as spent and the Settings card are in [endpoints-and-credentials.md](endpoints-and-credentials.md#per-endpoint-daily-token-budget). [AgentSessionStore.cpp `endpoint_daily_budget_refusal`](../src/kaarne/Storage/AgentSessionStore.cpp#L3011-L3015), [RoleBinding.cpp budget check](../src/kaarne/Mcp/RoleBinding.cpp#L647-L653), [ApiRoutes.cpp `resolve_endpoint_respawn` budget check](../src/kaarne/Mcp/ApiRoutes.cpp#L1627-L1634), [ApiRoutes.cpp interrupt-respawn note](../src/kaarne/Mcp/ApiRoutes.cpp#L15914-L15923)

## The `agent_profile` mirror is DEPRECATED

`agent_profile` is a derived mirror of the role (P fields) plus one variant (V fields). Write a role through the role routes above; the four profile routes (`GET`/`POST`/`PATCH`/`DELETE …/agent-profiles`) keep working and still sync into the revisions, but the dashboard no longer calls them for a role whose GET row carries the P fields. A role write refreshes every live mirror profile from the new revision.

Still reads the mirror:

- launch by **label** and the frozen `legacy_role_alias` for pre-v98 rows;
- `kaarne --edit-agent-profile` and `kaarne --check-profile-parity`;
- the orchestrator roster's `profiles` list.

Does **not** read it: the launch resolver and every gate read the bound policy and variant revisions (`build` checks `buildPrimaryCheckout` from the session's policy). Dropping the table is a later plan. [ApiRoutes.cpp DEPRECATED comment](../src/kaarne/Mcp/ApiRoutes.cpp#L30320), [RolePolicyStore.cpp mirror refresh](../src/kaarne/Storage/RolePolicyStore.cpp#L1863), [ToolsBuild.cpp `can_build_primary_checkout`](../src/kaarne/Mcp/Tools/ToolsBuild.cpp#L7256)

## Deploy notes: sessions running at the v98 deploy

- **What happens:** a session that was already running when the v98 daemon was deployed has no `KAARNE_AGENT_CAPS` in its environment until it is respawned. The guard hooks read missing caps as zero bits.
- **Effect:** the hooks deny that session's primary-checkout writes and merges through Bash, even for a Chief or a Verifier. This fails closed: nothing is allowed that should be denied.
- **Workaround until respawn:** use the kaarne `git` tool (`git(action="merge")` and the other write actions). It checks the session's binding on the daemon, so it still works.
- **Fix:** a resume, an interrupt-respawn or a context rotation (which launches a new successor) starts a process with the full guard env.

## Deploy notes: the v118 step

- **What the step does:** adds `agent_session.metered_grant` (nullable TEXT) and nothing else. The `can_launch_metered` bit is code only: the policy mask widens, no policy row changes, so **no role holds it after the deploy**. The owner ticks it on a role card (`PATCH …/role-policies/:key {"capabilities":{"launchMetered":true}}`). The step is guarded by `pragma_table_info`, so a replay is a no-op, and it is forward-only. [Schema.cpp v117 -> v118 step](../src/kaarne/Storage/Schema.cpp#L8161), [Schema.cpp `kAgentSessionMeteredGrantColumnDdl`](../src/kaarne/Storage/Schema.cpp#L3164)
- **Sessions running at the deploy:** their `metered_grant` is NULL and they keep running. A re-spawn (resume, interrupt-respawn, rotation) of a role-bound one whose binding is metered is refused with the "predates its endpoint's metered classification" text above. Launch a fresh session from the dashboard instead (that records `admin`), or tick the bit and launch from a session of that role.
- **A lead that launches metered variants needs the bit first.** Before relying on a lead that spawns a Haiku-via-API worker, tick `can_launch_metered` on that lead's role card; until then its launches are refused with the texts above.

## Deploy notes: the v119 step

- **What the step does:** adds `endpoint.daily_token_budget` (nullable INTEGER) and nothing else. It is guarded by `pragma_table_info('endpoint')`, so a replay is a no-op, and it is forward-only. There is no backfill: every endpoint reads NULL (no limit), so no launch is refused after the deploy until the owner sets a budget. The fresh-create path runs the same DDL string. [Schema.cpp `kEndpointDailyBudgetColumnDdl`](../src/kaarne/Storage/Schema.cpp#L3168-L3169), [Schema.cpp v118 -> v119 step](../src/kaarne/Storage/Schema.cpp#L8188-L8198), [Schema.cpp fresh-create](../src/kaarne/Storage/Schema.cpp#L8488)
- **Sessions running at the deploy:** unaffected. The budget is read at the next launch or respawn, from the usage already recorded on each session row.

## Permission ceilings

| Class | Claude `--permission-mode` | Codex `sandbox_mode` |
|---|---|---|
| `read_only` | `plan` | `read-only` |
| `ask` | `default`, `dontAsk`, unset | — |
| `accept_edits` | `acceptEdits`, `auto` | `workspace-write` |
| `unrestricted` | `bypassPermissions`, anything unknown | `danger-full-access`, anything unknown |

- **The `verifier` policy starts at `accept_edits`.** Every other policy starts `unrestricted` (today's behaviour) until the owner tightens it.
- **`auto` counts as acceptEdits-equivalent.** This is an implementation judgement: it keeps a check on every action. Changing it is a one-line edit in `claude_permission_class`.

## Shared policies (schema v107)

A role can use the same policy as another role, for example Senior Investigator sharing Investigator's tools and instructions. The policy that roles share is called the group root. Sharing is always an explicit owner action (`share` above); nothing is shared by default.

- **Storage:** `role_policy_ref(policy_id, ref_policy_id)`, one row per role that shares a root. No row means the role uses its own policy, which is how every role started. The v107 migration only adds the empty table, so every existing policy, revision, variant and profile row is byte-for-byte unchanged.
- **The role keeps its identity.** It keeps its own policy row, key, category (`role`) and revisions:
  - sessions bind to the role's own revision, as before;
  - gate bits stay keyed on the role's own policy key and category. A role that shares the verifier policy gets **no** close or merge bit;
  - the launch path is unchanged; it reads the role's own current revision.
- **Share writes one new revision of the role.** That revision holds the root's current tools, instructions, lesser capability bits, delegation depth, default brief and permission ceiling. Category is never copied. The same fields are copied onto the role's roster profiles, so a later roster edit cannot quietly revert the share. If the fields are already equal, nothing is written.
- **Editing a shared policy reaches every role that shares it.** `set-ceiling` on any member's key, or a profile edit of any member's P fields, writes the new fields as a new revision of every role in the group, in one transaction. A category edit stays with its own role. Revision numbers can differ between roles.
- **Running sessions keep the revision they are bound to**. `apply-to-running` stays per role key.
- **Unshare drops the reference.** The role already holds the shared content as its own current revision, so it carries on from there with no new revision. Later edits to the root no longer reach it.
- **One level only.** A share made on a member's key goes to that member's root. A role that other roles share cannot join another group; unshare them first.
- **MCP:** `orchestrator(action="roster")` carries the same `policyRef` and names a shared policy in its text. The share and unshare actions are HTTP admin only, like every other owner action on this page.

## Task rows: `preferredVariant`

- **HTTP:** `GET /api/work/tasks` and the plan detail carry `preferredVariant` on every task row (`""` when unset). `PATCH /api/work/tasks/:id {"preferredVariant": "<key>"|""}` sets or clears it. A key that names a metered variant anywhere in the workspace is refused with 409 (text in "Metered launches").
- **MCP:** `work(action="get")` on a task carries `preferredVariant` (`""` when unset), and `fields=["preferredVariant"]` selects it. `work(action="update", preferredVariant=...)` sets it.
