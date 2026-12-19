# Endpoints and credentials

An **endpoint** answers *where*: `baseUrl`, `serverKind` (`ollama`, `llama_server`, or `generic`), protocols (`anthropic-messages`, `openai-chat`, `openai-responses`, `ollama-native`), default model, optional `extraEnv`, agent/raw capability flags, and `allowRemote`. The endpoint also caches probe results; the probe differs by server kind. An endpoint is not a subscription login: an ambient Claude or Codex login needs no endpoint. [Schema.cpp `endpoint`](../src/kaarne/Storage/Schema.cpp#L1257-L1310), [Schema.cpp `endpoint_protocol`](../src/kaarne/Storage/Schema.cpp#L1325-L1329), [EndpointStore.cpp `is_valid_endpoint_protocol`/`is_valid_endpoint_server_kind`](../src/kaarne/Storage/EndpointStore.cpp#L229-L239)

For Anthropic's API, set **host-only** `https://api.anthropic.com`, not a URL ending in `/v1/messages` (or `/v1`, `/v1/chat/completions`, `/api`): the API refuses those with 400 because the client appends its own path. The configured base URL is passed to `ANTHROPIC_BASE_URL` without path rewriting. [HarnessRegistry.cpp:233-249](../src/kaarne/Orchestrator/HarnessRegistry.cpp#L233-L249)

## Credentials: as whom

A credential belongs to one endpoint. `principalId` absent means instance-wide; set means a personal BYOK/subscription reference or an admin-assigned credential for that principal. Two custody kinds exist: `server_held` stores the secret in the per-machine provider secret file keyed by credential ID, **not** in the database; `machine_local` stores only an `env:NAME` or `file:<path>` reference and resolves it on the spawning machine. Its secret is not sent in the credential row. `serverRunnerOnly` confines a server-held credential to server-runner sessions. [Schema.cpp `credential`](../src/kaarne/Storage/Schema.cpp#L1358-L1378), [CredentialStore.cpp `create_credential`](../src/kaarne/Storage/CredentialStore.cpp#L93-L112), [ApiRoutes.cpp `resolve_credential_secret`](../src/kaarne/Mcp/ApiRoutes.cpp#L1422-L1431)

Admins can group `server_held` rows into a credential pool. A principal receives one sticky assignment per endpoint (first use chooses a least-assigned member); `POST /api/endpoints/:id/resolve-credential` returns that principal's credential ID, not its secret, and returns null when there is no pool. A `principal_endpoint_grant` may restrict that principal's BYOK models; no row is unrestricted, and ambient subscription launches do not consult it. [Schema.cpp `credential_assignment`, `principal_endpoint_grant`](../src/kaarne/Storage/Schema.cpp#L1396-L1424), [ApiRoutes.cpp `…/pool-assignments`](../src/kaarne/Mcp/ApiRoutes.cpp#L29502), [ApiRoutes.cpp `POST /api/endpoints/:id/resolve-credential`](../src/kaarne/Mcp/ApiRoutes.cpp#L29628), [ApiRoutes.cpp `POST /api/agent-sessions` (grant check)](../src/kaarne/Mcp/ApiRoutes.cpp#L11817-L11844)

The endpoint's older `token` field remains separate. `POST /api/endpoints` and `PATCH /api/endpoints/:id` manage it in the same per-machine secret store; it is not a credential row. Prefer a credential for a named person or pooled team key. [ApiRoutes.cpp `POST /api/endpoints` token](../src/kaarne/Mcp/ApiRoutes.cpp#L28582-L28586), [ApiRoutes.cpp `PATCH /api/endpoints/:id` token/clearToken](../src/kaarne/Mcp/ApiRoutes.cpp#L28739-L28756)

## From selection to harness environment

Settings → Endpoints, or admin `POST /api/endpoints`, creates the target; `PATCH /api/endpoints/:id` edits it. Admin `GET`/`POST /api/endpoints/:id/credentials` and `PATCH /api/credentials/:id` manage credentials. Responses expose `secretSet` and a provenance description, never the secret value. Dashboard `POST /api/agent-sessions` can select `endpointId` and `credentialId`; the credential must belong to that endpoint. A role/variant can bind an endpoint, and resume/respawn retain session bindings. [ApiRoutes.cpp `POST /api/endpoints`, `PATCH /api/endpoints/:id`](../src/kaarne/Mcp/ApiRoutes.cpp#L28486-L28770), [ApiRoutes.cpp credential routes](../src/kaarne/Mcp/ApiRoutes.cpp#L29153-L29323), [ApiRoutes.cpp `POST /api/agent-sessions` endpoint/credential selection](../src/kaarne/Mcp/ApiRoutes.cpp#L11771-L11784), [docs/role-policies-and-variants.md](role-policies-and-variants.md#what-a-role-owns-what-a-variant-owns)

`orchestrator(action="launch", role=..., variant=...)` instead selects the role's configured profile endpoint; it does **not** accept raw `endpointId` or `credentialId` arguments. Use the dashboard/API launch when an explicit personal or pooled credential ID is needed. [ToolsOrchestrator.cpp launch comment](../src/kaarne/Mcp/Tools/ToolsOrchestrator.cpp#L4050-L4056), [ToolsOrchestrator.cpp profile endpoint resolution](../src/kaarne/Mcp/Tools/ToolsOrchestrator.cpp#L5859-L5861), [docs/role-policies-and-variants.md](role-policies-and-variants.md#what-a-lead-does)

For **Claude Code**, the resolved credential becomes the recipe's secret. Environment *names* by endpoint shape are:

| Shape | Recipe environment names |
| --- | --- |
| Local `ollama` or `llama_server` | `ANTHROPIC_BASE_URL`; clear `ANTHROPIC_API_KEY`; `ANTHROPIC_AUTH_TOKEN` (credential or local placeholder); `CLAUDE_CODE_SIMPLE_SYSTEM_PROMPT`; optional model aliases from `extraEnv` |
| `ollama-native` on another kind | `ANTHROPIC_BASE_URL`; clear `ANTHROPIC_API_KEY`; optional `ANTHROPIC_AUTH_TOKEN` |
| `openai-chat` gateway | `ANTHROPIC_BASE_URL`; clear `ANTHROPIC_API_KEY`; optional `ANTHROPIC_AUTH_TOKEN`; `CLAUDE_CODE_SKIP_FAST_MODE_ORG_CHECK`; `CLAUDE_CODE_ENABLE_GATEWAY_MODEL_DISCOVERY`; `CLAUDE_CODE_SIMPLE_SYSTEM_PROMPT` |
| `anthropic-messages` only | `ANTHROPIC_BASE_URL`; `ANTHROPIC_API_KEY` when a secret resolves, **not** `ANTHROPIC_AUTH_TOKEN` |
| Ambient subscription (no endpoint) | No endpoint override; inherit the machine's login |

The recipe checks local server kind first, then protocol priority `ollama-native` → `openai-chat` → `anthropic-messages`. An unsupported combination is refused, not silently sent to a cloud account. `extraEnv` is applied to the recipe, but a local endpoint drops an injected `ANTHROPIC_API_KEY`; guard variables `KAARNE_AGENT_ROLE`, `KAARNE_AGENT_POLICY`, and `KAARNE_AGENT_CAPS` are appended last. [HarnessRegistry.cpp:130-187](../src/kaarne/Orchestrator/HarnessRegistry.cpp#L130-L187), [HarnessRegistry.cpp:189-255](../src/kaarne/Orchestrator/HarnessRegistry.cpp#L189-L255), [docs/role-policies-and-variants.md](role-policies-and-variants.md#authority)

**Endpoint launches.** A `claude_code` launch, respawn or `orchestrator(action="launch", role=...)` bound to an endpoint with a base URL always goes through the harness recipe above, whether the secret comes from a `credentialId` or from the endpoint's own `token`; there is no separate hand-rolled environment for a no-credential endpoint. An `anthropic-messages`-only endpoint therefore delivers its key in `ANTHROPIC_API_KEY` (the `x-api-key` slot api.anthropic.com reads), not in `ANTHROPIC_AUTH_TOKEN`. Three refusals guard this:

- **Host-only base URL.** `POST`/`PATCH /api/endpoints` answer `400 bad_request` when the URL path ends in `/v1`, `/v1/messages`, `/v1/chat/completions` or `/api` (case-insensitive; trailing slashes, query and fragment ignored), saying the `baseUrl` must be the host only because the client appends its own path. Enter an `openai-chat` endpoint as, for example, `https://api.openai.com`. The check lives in the route, not the store, so rows created before the fix keep their stored URL. [EndpointStore.cpp `endpoint_base_url_error`](../src/kaarne/Storage/EndpointStore.cpp#L240-L271), [ApiRoutes.cpp `POST /api/endpoints`](../src/kaarne/Mcp/ApiRoutes.cpp#L28553-L28556), [ApiRoutes.cpp `PATCH /api/endpoints/:id`](../src/kaarne/Mcp/ApiRoutes.cpp#L28708-L28714)
- **No secret, no launch (409).** A `claude_code` launch or respawn bound to an endpoint that resolves no secret (no credential, no endpoint `token`) is refused with `409 conflict`, message "endpoint \"<label>\" requires an API key or a pool-assigned credential…", instead of starting on the ambient login. `ollama`/`llama_server` endpoints and `ollama-native` endpoints are exempt: their recipe supplies a placeholder or needs none (`endpoint_runs_without_secret`, which `endpoint_is_metered` below reuses). The 409 comes from `POST /api/agent-sessions` (a created worktree is removed first), from resume and from the respawn resolver; an interrupt-respawn cannot refuse, so it writes the same message into the session transcript as an `endpoint_needs_secret` note. `orchestrator(action="launch")` returns an invalid-params error carrying the same message. [EndpointStore.cpp `endpoint_runs_without_secret`](../src/kaarne/Storage/EndpointStore.cpp#L273-L287), [EndpointStore.cpp `endpoint_requires_secret_message`](../src/kaarne/Storage/EndpointStore.cpp#L299-L305), [ApiRoutes.cpp launch refusal](../src/kaarne/Mcp/ApiRoutes.cpp#L11906-L11916), [ApiRoutes.cpp `resolve_endpoint_respawn`](../src/kaarne/Mcp/ApiRoutes.cpp#L1690-L1694), [ToolsOrchestrator.cpp launch refusal](../src/kaarne/Mcp/Tools/ToolsOrchestrator.cpp#L5891-L5899)
- **Unsupported protocol.** If the recipe returns nothing (the endpoint advertises no protocol `claude_code` knows), `POST /api/agent-sessions` answers `400` rather than starting elsewhere. [ApiRoutes.cpp launch recipe call](../src/kaarne/Mcp/ApiRoutes.cpp#L11871-L11889)

Which environment *variable* carries the key is in the table above; this repository does not establish whether api.anthropic.com accepts a key sent as a Bearer token, so do not depend on it. [HarnessRegistry.cpp:233-249](../src/kaarne/Orchestrator/HarnessRegistry.cpp#L233-L249)

## Metered endpoints

An endpoint is **metered** when a launch on it bills an API credential. `endpoint_is_metered(serverKind, protocols, baseUrl)` is the one rule, written beside `endpoint_runs_without_secret`:

| Endpoint | `metered` |
| --- | --- |
| No base URL (the machine's own login) | `false` |
| `ollama` or `llama_server` kind, or any `ollama-native` protocol (`endpoint_runs_without_secret`) | `false` |
| Any other endpoint with a base URL (Anthropic, OpenAI, a hosted gateway, a `generic` host) | `true` |

[EndpointStore.cpp `endpoint_is_metered`](../src/kaarne/Storage/EndpointStore.cpp#L289-L297), [EndpointStore.hpp `endpoint_is_metered`](../src/kaarne/Storage/EndpointStore.hpp#L193)

- **The badge is the server's `metered`.** Every endpoint row from `GET`/`POST`/`PATCH /api/endpoints` carries `metered`. The Settings → Endpoints card shows `Local` when the server says `metered: false` on an endpoint with a base URL (or the kind is `ollama`/`llama_server`), `API` for the rest with a base URL, and `Ambient` with none. A session row carries `endpointMetered` for its bound endpoint, and the session board shows the same words (`API $` when the launch was a metered launch). The badge is the server's `metered`; the browser only falls back to the endpoint's `serverKind` and `baseUrl` when the field is absent (an older server). [ApiRoutes.cpp endpoint row `metered`](../src/kaarne/Mcp/ApiRoutes.cpp#L2188), [AgentSessionJson.cpp `endpointMetered`](../src/kaarne/Mcp/AgentSessionJson.cpp#L355), [endpoints.js `endpointBadge`](../web/views/settings/endpoints.js#L60), [sessionBadges.js `sessionEndpointBadge`](../web/views/sessionBadges.js#L74)
- **What the classification gates.** A launch of a role variant on a metered endpoint by an *agent session* is refused unless that session's own role holds `can_launch_metered`. A launch from the dashboard as a person is the approval and is exempt. Resume, interrupt-respawn and rotation re-check the grant recorded at birth. The refusal texts, the role bit and the deploy notes are in [role-policies-and-variants.md](role-policies-and-variants.md#metered-launches). [RoleBinding.cpp `resolve_launch_binding` metered branch](../src/kaarne/Mcp/RoleBinding.cpp#L612)
- **It changes nothing about secrets.** An endpoint that is metered still resolves its key exactly as above; a `generic` host with no secret is still refused with the 409 above, and now also needs the launching role's bit when a session launches it.

### Per-endpoint daily token budget

An endpoint may carry an optional **daily token budget**. It is independent of `metered`: any endpoint, local or API, can have one. [Schema.cpp `kEndpointDailyBudgetColumnDdl`](../src/kaarne/Storage/Schema.cpp#L3168-L3169), [EndpointStore.hpp `daily_token_budget`](../src/kaarne/Storage/EndpointStore.hpp#L101)

| Piece | Behaviour |
| --- | --- |
| Column | `endpoint.daily_token_budget`, nullable INTEGER. NULL = no limit. |
| Set it | `dailyTokenBudget` on `POST`/`PATCH /api/endpoints[/:id]` accepts a positive integer or `null` (clears it). `0`, a negative number or a non-integer is `400 bad_request`, `dailyTokenBudget must be a positive integer or null`. |
| Row JSON | Every endpoint row carries `dailyTokenBudget` (integer or `null`) and `spendToday`: `{"inputTokens","outputTokens","cacheReadTokens","cacheCreationTokens"}`. |
| What counts as spent | `inputTokens + outputTokens` only. The two cache figures are reported in `spendToday` but do not count toward the budget. |
| Which day | UTC. The sum is over `agent_session` rows bound to the endpoint whose `created_at` is on or after today's UTC midnight (`datetime('now','start of day')`), so a session counts toward the day it was created, with its usage so far. |
| The check | `spent >= budget` refuses. Equal to the budget is refused; one token under launches. |

[AgentSessionStore.hpp `EndpointSpendToday`](../src/kaarne/Storage/AgentSessionStore.hpp#L20-L27), [AgentSessionStore.cpp `endpoint_spend_today`](../src/kaarne/Storage/AgentSessionStore.cpp#L2999-L3010), [EndpointStore.cpp budget validation (create)](../src/kaarne/Storage/EndpointStore.cpp#L388-L389), [EndpointStore.cpp budget validation (update)](../src/kaarne/Storage/EndpointStore.cpp#L621-L622), [ApiRoutes.cpp `POST /api/endpoints` `dailyTokenBudget`](../src/kaarne/Mcp/ApiRoutes.cpp#L28530-L28540), [ApiRoutes.cpp `PATCH /api/endpoints/:id` `dailyTokenBudget`](../src/kaarne/Mcp/ApiRoutes.cpp#L28681-L28691), [ApiRoutes.cpp `endpoint_row_json` (`dailyTokenBudget`, `spendToday`)](../src/kaarne/Mcp/ApiRoutes.cpp#L2190-L2192)

**The refusal text** is built in one place, so every surface shows the same words:

> endpoint "<label>" has used <spent> of its <budget> daily tokens — launch refused until 00:00 UTC or a higher budget

[AgentSessionStore.cpp `endpoint_daily_budget_refusal`](../src/kaarne/Storage/AgentSessionStore.cpp#L3011-L3015)

| Surface | Answer |
| --- | --- |
| `POST /api/agent-sessions` (a launch that names a `role`/`variant`) | `400 bad_request`, the bare text. The route maps every resolver refusal to 400 (stays 400; only respawn/resume/rotation is 409 endpoint_budget_denied). |
| `orchestrator(action="launch")` | invalid-params error, prefixed `orchestrator(action="launch"): ` |
| Context rotation | `context rotation: <text> -- rotation refused, nothing was launched` (the surface prefix of every launch-binding refusal; only the metered-grant re-check refusals are unprefixed) |
| `POST /api/agent-sessions/:id/resume` | `409 conflict`, before the live process is killed |
| Interrupt-respawn | cannot refuse; a context-note transcript row with `phase` `endpoint_budget_denied` is written to the session transcript |

Nothing is spawned and no worktree is created on a refusal. The launch check runs in `resolve_launch_binding` after the metered check, against the **variant's endpoint**; the respawn check runs in `resolve_endpoint_respawn`, against the session's bound endpoint. [RoleBinding.cpp budget check](../src/kaarne/Mcp/RoleBinding.cpp#L647-L653), [ApiRoutes.cpp HTTP launch refusal (400)](../src/kaarne/Mcp/ApiRoutes.cpp#L11058), [ToolsOrchestrator.cpp MCP launch](../src/kaarne/Mcp/Tools/ToolsOrchestrator.cpp#L5276-L5280), [ToolsOrchestrator.cpp rotation](../src/kaarne/Mcp/Tools/ToolsOrchestrator.cpp#L13153-L13156), [ApiRoutes.cpp `resolve_endpoint_respawn` budget check](../src/kaarne/Mcp/ApiRoutes.cpp#L1627-L1634), [ApiRoutes.cpp interrupt-respawn note](../src/kaarne/Mcp/ApiRoutes.cpp#L15914-L15923), [ApiRoutes.cpp resume 409](../src/kaarne/Mcp/ApiRoutes.cpp#L17046-L17053), [ApiRoutes.cpp resume backstop 409](../src/kaarne/Mcp/ApiRoutes.cpp#L17284-L17289)

**What it does not check.** The budget guards launches that go through a role or variant binding, plus every respawn. A raw `POST /api/agent-sessions` that names no `role` or `variant` (only `endpointId`) does not reach `resolve_launch_binding` and is not budget-checked. A running session is never stopped when the day's total passes the budget: it only blocks the next launch or respawn.

**In Settings → Endpoints.** The card's foot line shows `today: 1.2M / 5M tokens` (input + output against the budget; `K`/`M` with one decimal) when a budget is set, and a `daily budget ≥ 80%` warning chip once spend reaches 80% of it. Both are computed from the row's own `dailyTokenBudget` and `spendToday`. The budget is a number field, "Daily token budget (blank = no limit)", on both edit forms; blank sends `null`. [endpoints.js `endpointBudget`](../web/views/settings/endpoints.js#L76-L81), [endpoints.js card foot](../web/views/settings/endpoints.js#L133), [endpoints.js chip](../web/views/settings/endpoints.js#L156), [endpoints.js budget field](../web/views/settings/endpoints.js#L572), [endpointDetail.js budget field](../web/views/settings/endpointDetail.js#L294)

## Two setup patterns

Both patterns are unchanged by the guard: a personal key and a shared team key each make a metered endpoint, so a human launching from the dashboard works as before, and an agent session that launches them needs its role's `can_launch_metered`.

- **Personal Anthropic API key:** create a `generic`, `anthropic-messages` endpoint at `https://api.anthropic.com`; add a `machine_local` credential with `principalId` for that person and `ref: "env:ANTHROPIC_API_KEY_ALICE"`. Set that **named variable in the spawning machine's environment** through the local secret manager; select the credential ID when launching. The API never needs the key in this credential request. [ApiRoutes.cpp `POST /api/endpoints/:id/credentials`](../src/kaarne/Mcp/ApiRoutes.cpp#L29176-L29239), [ApiRoutes.cpp `resolve_credential_secret`](../src/kaarne/Mcp/ApiRoutes.cpp#L1422-L1431), [ApiRoutes.cpp `POST /api/agent-sessions` credential branch](../src/kaarne/Mcp/ApiRoutes.cpp#L11784-L11889)
- **Shared team key:** an admin creates `server_held` credential rows on that endpoint, supplies each secret through the credential API's `secret` field from a secure source, and gives them one `credentialPoolId`. Resolve the principal's pool assignment and launch with the returned credential ID. Never paste a key into documentation, a transcript, or a command line. API responses contain only `secretSet`, not secret bytes. [ApiRoutes.cpp `POST /api/endpoints/:id/credentials` secret](../src/kaarne/Mcp/ApiRoutes.cpp#L29219-L29224), [ApiRoutes.cpp `credential_row_json` (`secretSet`)](../src/kaarne/Mcp/ApiRoutes.cpp#L29122-L29150), [ApiRoutes.cpp `POST /api/endpoints/:id/resolve-credential`](../src/kaarne/Mcp/ApiRoutes.cpp#L29628), [ApiRoutes.cpp `…/pool-assignments`](../src/kaarne/Mcp/ApiRoutes.cpp#L29502)

The harness process receives the resolved secret in the environment name above, so treat its process environment as sensitive. Credential APIs return metadata/provenance, not the secret; avoid placing secret values in logs or transcripts yourself. [ApiRoutes.cpp launch `resolve_credential_secret` call](../src/kaarne/Mcp/ApiRoutes.cpp#L11863), [ApiRoutes.cpp `credential_row_json`](../src/kaarne/Mcp/ApiRoutes.cpp#L29122-L29150)
