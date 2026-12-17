# Org charts: a declared organisation for agent work

Org chart and heartbeat: the file and its store, the routes and the resolution, launch enforcement, budgets, question tiers, and the two shipped charts.

An **org chart** says how many sessions of each role may run, who reports to whom, who may rule which kind of question, how much a node may spend per day, and
when a lead sleeps. It is a document you write or edit, import into a workspace, and optionally pick. **It is never forced**: with no chart
selected the plain delegation tree stays exactly as it is, and the install selects none. A chart changes nothing for a session that is already running.

## The two shipped charts

The install package carries two importable files in its `charts/` folder (in the source tree: `packaging/charts/`). Neither is imported, picked or made a default by
the install.

| File | Kind | What it declares |
|---|---|---|
| `engineering-v1.json` | `engineering` | Today's rules as data. One resident **Chief** (`maxLive` 1) that rules tier 1 only; up to **6 Overseers** on the heartbeat (`maxLive` 6, `stopLaunchingAt` 5, `maxChildren` 4), at most **half of them on Codex** (`maxShare` 0.5); the Implementer, Senior Implementer, Verifier, Investigator and Planner pools under them; tier 2 and 3 go to the user; the **engineering flow** `implement` → `verify` → `lane_merge` → `merge` at the Overseer, with `daemonAdvances` true. |
| `marketing-v1.json` | `marketing` | **No Chief.** A *Marketing lead* (policy `overseer`, on the heartbeat) reports straight to the user and launches a Writer (`implementer`, variant `claude-api`), a Reviewer (`verifier`) and a Researcher (`investigator`). Public copy is tier 2, so the user approves it. The flow is `draft` → `review` → `approve`, with `daemonAdvances` false: nothing is advanced for you and there is no gate or merge. |

Both files are `enforce`, carry `"workspaceDefault": false`, name no workspace and use the principal slug `owner`. They hold the numbers of the standing rules
(at most 6 Overseers, at most 4 children each, at most half Codex), so with `engineering-v1` selected the Chief no longer applies those by hand. Without a chart
the rules stay what they were: standing memories the Chief follows.

### Before you import

1. **Principal.** `user.principal` is a principal slug. Change `owner` to yours if it differs. The import does not look the slug up today.
2. **Variants.** A node may only name variants that are **live and approved** on its policy. A fresh install ships one variant per role, `claude`. The charts also
   name `codex` (planner, overseer, implementer, investigator) and `claude-api` (implementer, and the marketing Writer). If your roster lacks one, the import is
   refused with one line per missing variant, for example `nodes[overseer].variants: "codex" is not a live approved execution_variant of policy "overseer"`. Either
   attach and approve the variant on that policy first, or delete it from the node's `variants` (and, for the Overseer, the share cap goes with it).
3. **Instance caps.** The sum of every node's `maxLive` must not exceed `max_running_sessions` (engineering-v1 adds up to 33), and `maxChildren` must not exceed
   `max_children_per_parent` (the lower of the two wins at launch).

## File shape

Strict JSON, one object, UTF-8. The reader refuses an unknown key, a duplicate key at any depth, a wrong type and a file over 256 KB; it reports **every** problem
it finds, not the first. No value may hold a path, a secret or a model id: models, endpoints and credentials stay on the roster, so a chart is the same on every
machine.

```json
{ "kaarneOrgChart": 1, "name": "engineering-v1", "kind": "engineering", "enforcement": "enforce", "workspaceDefault": false,
  "user":  { "id": "owner", "principal": "owner", "rules": ["tier3"], "reach": "inbox" },
  "questionClasses": [ { "tier": 3, "name": "high risk", "matches": ["deploy", "delete"], "ruledBy": "owner", "tell": [] } ],
  "nodes": [ { "id": "chief", "policy": "chief", "variants": ["claude"], "reportsTo": "owner", "maxLive": 1, "rules": ["tier1"], "residency": "resident" },
             { "id": "overseer", "policy": "overseer", "variants": ["claude", { "key": "codex", "maxShare": 0.5 }], "reportsTo": "chief",
               "maxLive": 6, "stopLaunchingAt": 5, "maxChildren": 4, "residency": "heartbeat" } ],
  "flows": [ { "at": "overseer", "steps": ["implement", "verify", "lane_merge", "merge"], "daemonAdvances": true } ] }
```

| Key | Meaning |
|---|---|
| `kaarneOrgChart` | Format version, required. This binary reads `1`; a higher number is refused. The shipped charts carry this spelling. This is the only spelling read. A file, or a stored revision, whose top level carries no `kaarneOrgChart` is refused, and the refusal lists the top-level keys it does carry (the first five, printable, each clipped at 80 characters); a key in any other spelling is not a format key. A stored revision that is refused is still kept byte for byte, but it governs nothing: see *A chart that cannot be read* below. |
| `name` | The chart's name, unique per workspace: `[A-Za-z0-9][A-Za-z0-9_-]*`, at most 200 bytes. The name comes from the bytes. |
| `kind` | Required: `engineering`, `marketing`, `research` or `custom`. A label for people; it changes no rule. |
| `workspace` | Optional workspace slug. Absent = importable into any workspace. Present = the import is refused anywhere else. |
| `enforcement` | `enforce` (the default) or `advise`. See below. |
| `workspaceDefault` | Whether the chart declares itself its workspace's default. Shipped charts say `false`. |
| `user` | The human node, required. `id`, `principal` (slug), `rules` (a list of `tier1`/`tier2`/`tier3`; must hold `tier3`), `reach` (`inbox`, or `push` to also push), `no_answer` (optional; see below). |
| `questionClasses[]` | `tier` (1 to 3), `name`, `matches[]` (keywords), `ruledBy` (a node id or the user's id), `tell[]` (node ids and/or the user's id). |
| `nodes[]` | One entry per role slot; below. At least one. |
| `flows[]` | `at` (a node id), `kind`, `steps[]` (at least one), `daemonAdvances` (bool), `exceptionsWake` (a node id or the user's id; default = `at`). |

A node:

| Key | Meaning |
|---|---|
| `id`, `title`, `policy` | `id` is the chart's own handle; `title` is free text for people; `policy` is a roster policy key (`chief`, `overseer`, `planner`, `implementer`, `senior-implementer`, `verifier`, `investigator`, ...). Two nodes may share a policy (a Writer and an Implementer are both `implementer`). |
| `variants[]` | Narrows the policy's variants to these keys. Each is `"codex"` or `{ "key": "codex", "maxShare": 0.5 }`. `maxShare` (in the range above 0 up to 1) caps that variant's share of the node's live sessions. Absent = not narrowed. |
| `reportsTo` | A node id or the user's id. This is the **intended** line; `spawned_by` is the realised one. |
| `maxLive`, `stopLaunchingAt` | At most this many sessions on the node, **running and sleeping**; launches stop at `stopLaunchingAt` (the remainder is kept for rotation). `stopLaunchingAt` may not exceed `maxLive`. |
| `maxChildren`, `maxPerParent` | Live children of one session of the node; live sessions of the node under one parent. |
| `mayLaunch[]`, `launchNeedsOkFrom` | Node ids this node may launch; a node whose launches need another node's OK (see [Launch OKs](#launch-oks-launchneedsokfrom-and-orchestratoractiongrant)). |
| `rules[]`, `mayRedirectUp` | Question tiers the node may rule (`tier1`, `tier2`; `tier3` is the user's alone) and whether it may send a question up once. |
| `budget` | See Budgets. |
| `residency`, `run`, `wakeOn`, `heartbeat`, `coalesceSeconds` | See Heartbeat fields. |

## Invariants on load

Checked when a file is validated or imported; all problems are listed at once, each naming the node or field:

- The user node exists, holds `tier3`, and is the **only** tier-3 ruler: no agent node lists `tier3`, and a tier-3 question class is `ruledBy` the user.
- Every `policy` is a roster policy of the workspace and every variant a live approved variant of that policy.
- Every reference resolves (`reportsTo`, `mayLaunch`, `launchNeedsOkFrom`, `ruledBy`, `tell`, `flows[].at`), ids are unique and never collide with the user's id. The id `unassigned` is reserved (for a node and for the user): it is the tag a launch gets when the chart
  has no node for it, so a node of that id would be indistinguishable from "no node". The refusal reads `nodes[unassigned].id: "unassigned" is reserved ... -- pick another id`.
- No reporting cycle.
- Depth: a node that launches anything, at chart depth `d` (a node reporting to the user is depth 0), needs `d + 1` at most its own policy's `max_delegation_depth`.
  A node that launches nothing is not constrained.
- The sum of every `maxLive` is at most `max_running_sessions`; each `maxChildren` is at most `max_children_per_parent`.

A chart with no Chief is valid: a node may report straight to the user (see `marketing-v1`).

### `user.no_answer`: what happens when the user does not answer

Optional, additive, and no format bump: a chart without it, every earlier revision and both shipped charts stay valid unchanged.

```json
"user": { "id": "owner", "principal": "owner", "rules": ["tier3"], "reach": "inbox",
          "no_answer": { "after_seconds": 86400, "then": "escalate", "escalate_to": "chief" } }
```

| Key | Meaning |
|---|---|
| `after_seconds` | Required inside `no_answer`. A whole number from 0 to 31536000 (a year): how long a question may wait for the user. |
| `then` | Required. `escalate` (hand the question to `escalate_to`), `default` (take the default answer) or `hold` (keep it waiting). |
| `escalate_to` | A node id. Required with `then: "escalate"`, refused with any other `then`. It must be a node of this chart; the user node itself is refused, since that is the one who did not answer. |

Absent = today's behaviour: the question waits in the Inbox until the user answers. The key uses the snake_case spelling the ruling gave; the rest of the file is camelCase.
Today the daemon reads, validates and stores the key and the editor writes it; nothing acts on it yet when a question goes unanswered.
Each problem names its field, for example `user.no_answer.then: "shrug" is not one of escalate | default | hold` or `user.no_answer.escalate_to: "ghost" is not a node of this chart`.
In the editor (user node, "When no answer for"), "no deadline" removes the key.

## Resolution: which chart governs a piece of work

The first of these that exists:

1. the **task's** own `organisation`,
2. the **plan's** `organisation` (for a task: its own plan's when none is given),
3. the **workspace's default** chart,
4. **none**: no organisation is declared and the delegation tree works as it does today.

`organisation` is a chart **name**, set with the `work` tool on `plan`, `add` and `update` (an empty string clears it). The chart is always the workspace's own. A chart's
newest revision governs; a session records which chart, revision and node it was launched under, and later edits never stop, re-parent or re-role it.

## Enforce and advise

Once a chart governs, `enforcement` decides what a launch over a node's limit does:

- **`enforce`** (the default) refuses the launch and names the node and the number, for example *overseer: 6 live (incl. 1 sleeping) of maxLive 6*.
  The limits are `maxLive`, `stopLaunchingAt`, `maxChildren`, `maxPerParent`, a variant's `maxShare` and a node's budget `refuseAt`.
- **`advise`** lets the launch through and warns, on the session row and in the response. It is a per-chart switch: set `"enforcement": "advise"` in the file. `kind`,
  `enforcement` and `workspaceDefault` are fixed by a chart's revision 1 (a later revision that changes one is refused), so to switch a chart you already imported,
  import the changed file under a new `name`.

Either way: a launch that names no node of the chart is tagged **unassigned** and allowed, never refused; the instance caps and the delegation-depth rule apply
exactly as without a chart; and nothing a chart says ever stops a running session, except that a node's `run` caps end a lead's run the way its profile's do (see [Heartbeat fields](#heartbeat-fields)).

### Dashboard launches (`POST /api/agent-sessions`)

A launch from the dashboard or the HTTP API goes through the **same gate** as `orchestrator(action="launch")`: the same chart resolution (task, then plan, then workspace
default), the same node choice (`node` in the body picks one, else policy and launcher), the same sentences, and the row is bound to the chart, revision and node it
sat on. The answer carries `orgChart`, `orgNode` and, under `advise`, `chartWarnings`. A refusal is **409** (`refused`) with the tool path's text, an unusable `node` is 400,
and nothing is spawned or written. Operator launches are **not** exempt: no ruling makes them advise-only, so `enforce` refuses them like anyone else. What the
operator's launch lacks is a launching session, so there is no `maxPerParent` for it, `launchNeedsOkFrom` is met, and the launcher's `maxChildren` has nothing to count.

### Sessions that predate the chart

A session running or sleeping before the chart existed has no node. It still holds a seat, so a launch counts it **by policy key and parent**: a live session of the same
workspace with no chart binding sits on the node a new launch of its policy, under its own parent's node, would pick (the rule for a launch with no `node=`: the nodes of
that policy; those reporting to its parent's node or named in its `mayLaunch` preferred; with no parent node, those reporting to the user). One candidate counts there;
none, or several, counts nowhere, as a launch there would be tagged unassigned. Such a session counts toward `maxLive`, `stopLaunchingAt`, `maxPerParent` and a variant's
`maxShare` like a bound one, and a refusal says so: *node overseer: 6 live (incl. 1 sleeping, 2 unbound) of maxLive 6*. The chart writes nothing to it and never stops it;
a session with no role, or one on another chart, is not counted. Only a Maintainer writes a node onto it, by an assign (next section).

### Assigning a running session to a node

A session with no node stays off the chart through every rotation: a launch binds, a rotation copies, nothing
else wrote a node. Under `enforce` such a session's `orchestrator grant` is refused (*node (none) is not the OK node ...*), a node whose `launchNeedsOkFrom` is its
role cannot be launched under it, and it rules no question by tier. An **assign** puts it on a node:

- **By whom.** A Maintainer of the session's workspace (an instance admin passes), or the operator on stdio. An agent session's call is refused, whatever its role.
- **What.** A session that is running or sleeping and has no node (none, or `unassigned` on the same chart), onto a node of the chart that **governs it**: the
  chart a launch from the session's origin would resolve (task, then plan, then the workspace default).
- **What is written, on the session row.** `org_chart_id`, `org_chart_revision` (the chart's newest), `org_node`, and two columns of their own: `org_bound_by`
  (`principal:<id>` or `operator`) and `org_bound_at` (UTC). The session rows answer them as `orgChartId`, `orgChartRevision`, `orgNode`, `orgBoundBy` and
  `orgBoundAt` (`orchestrator get` with `fields` or `full`); a binding made at launch has `orgBoundBy` and `orgBoundAt` null.
- **Rotation.** A successor of an assigned session carries the same binding, who and when included, as it carries any binding. A successor of a session with no
  node still gets none.
- **The caps.** From then on the session is a bound session of the node: it holds its one seat as `bound: true` in the live block, it is no longer counted as
  *from before the chart*, and it is not counted twice. The grant, the OK for `launchNeedsOkFrom` and the tier rule follow its node like any bound session's.
- **Refusals** (nothing is written): the session is not running; it already has a node (no move or unassign yet); no chart governs it, or the chart
  named is not the one that does; the node is not in the chart's newest revision; the node's `policy` is not the session's role policy; the node is at `maxLive`.
  `maxLive` is counted as a rotation counts it: everyone live on the node **besides the session's own lineage**, the sessions from before the chart that the gate
  places there and launches in flight, so a session the gate already counts on the node is never refused by its own seat: *node chief: 1 live besides this
  lineage, of maxLive 1*. Under `advise` that sentence is a warning on the answer (`chartWarnings`) and the assign goes through. No other cap is checked.

| Path | Call |
|---|---|
| Route | `POST /api/workspaces/:slug/org-charts/:name/assign` with `{"sessionId", "node"}`; `:name` must be the chart that governs the session. 200 = `{sessionId, orgChart, orgChartId, orgChartRevision, orgNode, orgBoundBy, orgBoundAt, chartWarnings}`; a refusal is **409** `refused` with the sentence, a caller below Maintainer 403, an unknown session (or one of another workspace) 404, a malformed body 400. |
| Tool | `orchestrator(action="assign", sessionId, node)`; the same answer, a refusal is an error led by `orchestrator(action="assign"): assign refused: `. |

**Where the dashboard reads this.** `GET /api/workspaces/:slug/org-charts/:name` answers the same count in its `live` block. Each entry of
`live.nodes[]` has, besides `node`, `sleeping`, `launching`, `usedToday` and `budget`:

| Key | Meaning |
|---|---|
| `live` | Running + sleeping sessions on the node, **including** the sessions with no binding that a launch counts there. |
| `unbound` | How many of `live` have no binding. |
| `sessions` | Who `live` counts: `[{ "sessionId", "bound" }]`. `bound: true` is a session recorded on the node at launch or by an assign; `bound: false` is one that predates the chart and is counted there by the rule above. Bound sessions come first, each group oldest first. |

The route calls the launch gate's own rule, so it cannot place a session differently from a launch. A session that counts on no node (no role, no candidate, several
candidates) is in no node's `sessions`. The number a refusal names is `live` + `launching`: *node overseer: 6 live (incl. 1 sleeping, 2 unbound, 1 still launching) of
maxLive 6* is `live` 5, `sleeping` 1, `unbound` 2, `launching` 1. So the Organisation page's live / max now includes unbound sessions; before this it showed bound sessions only
and could read 4 / 6 on a node a launch refused as full.

**Rows whose process is gone.** A launch leaves out a running row whose recorded process it has proven gone (pid + start token; the refusal then ends *not counted: N
stale running row(s) ...*). The route runs the same probe, so such a row, bound or not, is not in `live` and not in `sessions` even before the reaper has changed its
status.

Two limits. A launch places an unbound session by the chart's **newest** revision, so the live block does too, also under `?revision=N`: an older revision's nodes are
listed, and an unbound session sits on one only if the newest revision puts it on a node of that id. And the bound part of `sessions` is a second read after the
counts, so a bound session starting or ending between the two shows in one before the other.

**Batches and `node=`.** `orchestrator(action="fanout")` checks the whole batch against the chart before it launches anything: each task's launch is counted on top of the ones
before it, and when `enforce` would refuse any one of them, nothing is launched or claimed and the refusal names the node, the number and which launch of the batch it was, for example
*node implementer: 3 live under this parent of maxPerParent 3 (launch 4 of 4, task ...) -- nothing was launched*. `advise`, an unassigned role and no chart never refuse a batch.
The check is a read; each launch still takes its own atomic slot, so a launch racing in from another session can still fail a single task, reported under `failed`. An explicit
`node=` is passed through by `launch`, `handoff`, `fanout` and `vote`, and has to be a node of the chart whose policy is the launch's role.

### Launch OKs: `launchNeedsOkFrom` and `orchestrator(action="grant")`

A node with `launchNeedsOkFrom: chief` can be launched by a session sitting on `chief`, by the operator, or by a session holding a **grant** from `chief`
(built as a `kaarne_meta` row, no table and no schema step). The Overseer asks the Chief (`orchestrator send`); the Chief runs:

```
orchestrator(action="grant", sessionId="<overseer>", node="senior-implementer", originId="<task>"?, ttlSeconds=1800?)
```

- **Who may grant.** Only a session on the node's `launchNeedsOkFrom` node, in the chart that governs the launch (task, then plan, then workspace default). The
  grantor and its node come from the caller's own session row, never from an argument. Refused: another node (*grant refused: node overseer is not the OK node for
  senior-implementer (launchNeedsOkFrom chief)*), a grant to the grantor's own lineage (it needs none), a node with no `launchNeedsOkFrom` (*nothing to grant*), no
  governing chart, the operator (who needs no grant), and a **user-node OK**.
- **A user-node OK is the operator's alone for now.** When `launchNeedsOkFrom` names the user's id, no session can grant it; the operator launches the node directly.
  A dashboard grant button is not built.
- **Single use, 30 minutes.** A grant lets the grantee launch the node **once**. `ttlSeconds` defaults to 1800 and cannot be longer. The row is
  `launch_ok:<chart>:<node>:<ok node>:<grantee lineage>:<origin task|->:<random>`, its value the unix second it expires; expired rows are swept in the transaction
  that sweeps the `org_slot:` reservations.
- **Bound to the lineage**, `COALESCE(lineage_id, session_id)`: a context rotation of the Overseer keeps it. With `originId`, only a launch from that task spends it.
- **Spent in the reservation's transaction**, after every cap admitted: a launch refused by `maxLive` or any other cap leaves the grant unspent. Two launches racing for one
  grant: exactly one spends it (the DELETE must remove one row); the other is refused. A grant counts only while its OK node is still the node's `launchNeedsOkFrom`:
  after a chart edit it no longer applies, and the refusal says so. Under `advise` no grant is needed and none is spent. A rotation successor never needs one.
- **The refusal tells why**: *... and this launcher does not sit on it; no live grant (ask chief for orchestrator(action="grant", sessionId="...",
  node="senior-implementer"))*, or *a grant from chief expired at <UTC>*, *exists for another session*, *exists for another task*, *no longer matches OK node X*.
- **Audit.** The grant and its use are notes on the origin task (the use goes on the grant's task, else the launch's): who granted, to which lineage, for how long, and
  the launching session. There is no list of open or expired grants; that needs the grant table (option C) and a schema step.
- **Caveat.** The gate cannot tell a launch that will succeed from one whose worktree or spawn then fails: such a launch has already spent its grant. Ask for another.
  `fanout`'s dry run spends nothing but counts each grant for one member only.

## Question tiers

Every question has a tier, 1 to 3. The asker proposes one (default **1** when an agent session asks and names none, so a routine question reaches the Chief; **2** for a human or the operator; the ask response then reports `tierSource` `default`, though the stored `tier_source` stays `asker`); the chart's `questionClasses[].matches` may **raise** it, never lower it (a keyword is a
case-insensitive substring of the title, body or link text, with `-` and `_` read as a space); the stricter tier wins; a human may re-tier. With no chart, one built-in
class sends deploy, delete, force-push, migrate, money, external service, credential and org chart to tier 3.

- **Tier 1, routine** (next task, relaunch, retry a gate once): ruled by the Chief in `engineering-v1`.
- **Tier 2, design within the plan**: ruled by the first node whose `rules` hold `tier2`, otherwise by the user. In `engineering-v1` no node does, so tier 2 goes
  to the user, as today. To let the Chief rule it, add `"tier2"` to the Chief's `rules` (and set that class's `ruledBy` to `chief`) in a new revision.
- **Tier 3, high risk**: always the user. An agent node cannot answer it, whatever the file says.

A `questionClasses[]` entry also says who rules and who hears of a question of its tier. When a keyword of a class of the question's **final** tier matches:

- `ruledBy` names the ruler. The user node sends the question to the user even where a node's `rules` would cover the tier. A node is used only if its `rules` cover the tier
  (a node cannot answer past its own `rules`, so naming one that does not cover it falls back to the tier rule above). Tier 3 is always the user.
- `tell[]` lists who is told without being asked to rule: a node gets a `question` wake event (its live session, or the node until one is launched). The user's id in `tell[]`
  changes nothing: the daemon opens no Inbox thread for a question (see "Reaching the user"); the question is an open row in Needs you and on the Questions page. The ruler itself is never told twice.

A class of another tier changes nothing: the class is found by the tier the question ends up with, so a human re-tier looks at the class of the new tier. The same rule tiers the
`questions` given to `work(action="plan")` (the chart named by `organisation`, else the workspace default, else the built-in class) and the ones raised by `work(action="ask")`; the
plan response carries a `tiers` list like `ask`.

Who may change a tier: the MCP `work(action="update", tier=N)` needs Maintainer (the gate every content edit has), and the dashboard's `PATCH /api/work/questions/:id` with
`{"tier": N}` needs an administrator like every edit that route makes; both go through the same code, record the old tier and ruling node in the question's edit history, and wake the new
ruler. `GET /api/work/questions` and the plan detail show `tier`, `tier_source` (`asker`, `rule` or `human`) and `ruled_by` (a node id, or `user`).

**Reaching the user.** The daemon opens no Inbox thread and sends no message for a question (a thread per tier-3 question buried the Chief discussion). A question the user rules is an open
question: it shows in Needs you and on the Questions page, and, when the instance sets `KAARNE_PUSH_URL`, the existing push relay carries it: every new open question and every new
Inbox thread is one fixed-text push per member per minute ("something needs you - question"), nothing of the title or body. Re-tiering an existing question pushes nothing (the person just did it).

An agent node may answer a question only up to the highest tier in its own `rules`; the answer is recorded as a decision citing the chart revision.
An agent session cannot silently re-rule a question that is already answered: `work(action="answer")` refuses it unless the call passes `supersede=true` (then the earlier decision is superseded as usual). A human or operator re-answer needs no flag.

## Budgets

A node's `budget` caps what its sessions spend per UTC day. Counting is raw tokens per tier, with no weighting and no prices: input, cache creation,
cache read and output.

```json
"budget": { "tokensPerDay": 3000000, "per": "session", "warnAt": 0.8, "refuseAt": 1.0 }
"budget": { "perDay": { "input": 200000, "cacheRead": 4000000, "output": 100000 }, "per": "node" }
```

Give **exactly one** of `tokensPerDay` (the plain sum of the four tiers) or `perDay` (each stated tier checked alone). `per` is `node` (the node's total, the default) or
`session` (each session on its own, with its rotation successors). `warnAt` and `refuseAt` are shares of the cap in the range above 0 up to 1 (`refuseAt` not below `warnAt`). A warning is raised **once a
day per node**; in `enforce`, crossing `refuseAt` refuses launches **and wakes** of that node (the wake stays ready and the user is told once; a human's Wake overrides it).
Without `warnAt`, crossing `refuseAt` is the warning; with neither nothing warns, and without `refuseAt` nothing is refused. A session that reports no usage (Codex) counts as zero.

The shipped charts carry **no** budgets, because today nothing caps spending. Add one to a node in your own copy when you want it.

### How the count works

1. **Several writers count once.** Any number of connections or daemons on one database may accrue at the same time, on SQLite and on Postgres. Each accrual is one
   transaction that first writes the single `kaarne_meta` row `org_usage.accrual_lock`, so the next writer waits and then finds that growth already counted. That also holds for
   two writers on either side of UTC midnight.
2. **Usage goes to the UTC day that first sees it, and is never lost.** The daemon's wake pass adds a session's growth since the last pass to the day of that pass, so usage from
   the last moments before midnight (one pass plus the 10 s usage flush) can land on the next day. Deleting a session first adds its remaining growth to today. A session's day rows
   are never deleted with it, and what they sum to is what has been counted, so a replay adds nothing.
3. **A budget stops new starts, not running sessions.** A launch reads the day's rows plus the growth no pass has counted yet, so it does not wait for a pass. A wake pass counts
   before it decides, so a wake reads the same. Two things remain: less than 10 s of one turn per session that has not been flushed, and whatever sessions already running spend
   until they next sleep or end. A budget never stops them, so a node can end the day over its cap by that much. Two launches at the same moment can both pass (the check is read
   before the slot is reserved). The usage shown by `orchestrator get` and the org chart page comes from the day rows and can lag by one pass.
4. **A rotation continues the count.** A successor continues its lineage's `per: session` counter for the day: what its predecessors spent that day counts against it, also after
   a predecessor is deleted. The lineage is named by its root's id, in refusals and on the org chart page. Rotating is not checked against the budget, so a session over its ceiling
   may still rotate; the successor is held at its next wake. The counter starts again each UTC day.
5. **`per: session` refuses a launch while a live session is over its ceiling.** In `enforce`, a launch onto the node is refused while any running or sleeping lineage on it has
   reached `refuseAt` today, and the refusal names that lineage. A lineage that has ended holds nothing back, because a new session has its own ceiling; use `per: node` to cap
   the day. To launch again, stop the session over its ceiling, wait for the next UTC day or raise the budget. A wake is decided for that session's own lineage only.
6. **Only sessions bound to a node count.** A session counts if its launch bound it to a chart and a node. A session with no chart, or on `unassigned`, never counts, and a launch
   that does not bind (see the launch rules above) is outside every budget. Nothing is back-dated: a counter a bound session already holds at its first pass lands on that pass's day.

### Who is told, and what passes a budget

1. **A warning needs nobody to be running.** Crossing `warnAt` (or `refuseAt` on a node with no `warnAt`) opens one Inbox thread from the daemon per node per UTC day. The thread belongs to the
   workspace, not to a session, so a node whose sessions have all ended still warns, and deleting a session takes nothing with it. With a session live on the node, that session also gets a
   rail notification (`node_budget_warn`) and its lead a `budget` event. With none, the live session on the node it `reportsTo` gets the event. A rail notification goes when its session is
   deleted and is not raised again that day: the thread is what makes it once.
2. **A refusal tells the user once.** The first refused launch or refused wake of a node that UTC day opens one Inbox thread; launches and wakes share it, and it says which came first. A batch
   refused by `orchestrator(action="fanout")`'s check counts as a refused launch. Telling the user never delays or changes a refusal. A launch refused by a cap is the caller's to read, and
   `advise` refuses nothing, so neither opens this thread. The thread's sender reads **Budget** in the Inbox. It reaches a person by the ordinary new-thread push (see Reaching the user); the chart's `user.reach` is
   not read for it.
3. **A human passes a budget; an agent does not.** The Wake button, or a message a person sends a sleeping session from the dashboard or an Inbox thread, lets that session's wake through,
   and every held event goes with it. A person who writes to a held session expects an answer, and has the same say as the Wake button. An agent's or the operator's message stays held, and
   the next wake delivers it. Nothing passes a budget for a launch: raise the budget, or wait for the next UTC day.
4. **Who reads these threads.** The instance's admins and the principal the chart's newest revision names as `user.principal`, whether or not that one is an admin. The same goes for a thread
   about a question the user rules or is told of. Reading still needs membership of the workspace, and **a chart never grants that**: a `user.principal` who is no member, an unknown slug or a
   revoked one is written to the daemon's log, and the admins still read the thread. Nobody can reply to these threads.
5. **The digest shows it.** A woken lead reads its node's day in the digest's Budget section: the four tiers, what it has crossed, and why it is awake past `refuseAt` (a human woke it, or the
   chart only advises). No chart, no node and no budget each say so. The header names the node.

## Heartbeat fields

A lead does not have to stay awake while its children work. A sleeping lead holds no running slot, keeps its subtree, and is woken by the daemon when events are ready.

| Key | Meaning |
|---|---|
| `residency` | `resident` (the lead's process stays alive and loops, as today) or `heartbeat` (it sleeps between wakes). Absent = not stated, the profile decides. `engineering-v1`: the Chief `resident`, the Overseers `heartbeat`. |
| `run` | The cap on one wake's run: `maxTurns`, `maxMinutes`, `maxTokensW` (weighted tokens: input + 2 x cache creation + 0.1 x cache read + 5 x output). **0 = off.** A run that hits a cap hands off and sleeps. Each value stated here wins over the profile's, an explicit 0 included; each one left out is the profile's. `idle_sleep_minutes` has no chart key and stays the profile's. It applies to leads only, read from the chart's newest revision, under `enforce` and `advise` alike: it is a setting, not a limit. A session on no node keeps its profile's caps. The shipped Overseer and Marketing lead use the profile defaults: 40 turns, 60 minutes, no token cap. |
| `wakeOn[]` | The event kinds that wake the node: `report`, `attestation`, `lane`, `question`, `message`, `child`, `budget`, `timer`, `flow`, `poke`. Absent = every kind from the node's own subtree plus its questions and messages. |
| `heartbeat.timerMinutes` | Wake the node this often even when nothing happened. Absent = off. |
| `coalesceSeconds` | Events for one node inside this window are delivered as one wake. Absent = the daemon default, 20 seconds. |

A node's `maxLive` counts running **and** sleeping sessions, so "6 Overseers" still means six pieces of organised work, not six processes.

### Rotation successors and `maxLive`

A node at `maxLive` gets no new successor. **A lineage is one slot:** a successor replaces its predecessor, so the count leaves out every row of its own lineage, a predecessor still running behind it included, and asks whether anyone *else* fills the node. So a lineage is never refused by its own slot. With `maxLive` 6 and 6 live, each of the six still rotates; it takes six **others** to refuse one, which happens when a new revision lowers `maxLive` under running sessions, or when sessions that predate the chart or launches in flight fill the rest:
*node overseer: 6 live (incl. 1 sleeping) besides this lineage, of maxLive 6*.

- The chart's newest revision decides. `advise` launches the successor and puts that sentence on its row. A session tagged `unassigned`, or on a node the chart no longer has, answers to nothing.
- `maxLive` alone applies: `stopLaunchingAt` exists to keep room for exactly this, and the other caps count nothing a replacement adds.
- A **stopped** predecessor holds no slot, so its successor takes a new one. The same count applies, and the check and the reservation are atomic.
- A **wake** that would be a successor and is refused resumes the same sleeping session instead, even outside the cache TTL, when it has a harness session to resume and its context is at or under its threshold. A cold rebuild costs less than a lead that cannot wake. Otherwise the wake has failed: the events stay ready with `refusal_reason` `max_live`, it retries with the usual backoff, and after the last attempt raises `lead_no_wake` once. A later event starts a new round and the held events go with it; a slot freeing up does not by itself.
- A **threshold rotation** that is refused is a failed attempt like any other: the session keeps running, the error names the node and the number, and the attempt is retried with backoff.

### Wakes addressed to a node

An event can be addressed to a node with nobody to wake yet: a bound session with no parent whose `reportsTo` node is unstaffed, or a question ruled by such a node. The row is keyed by its chart, `n:<chart id>/<node id>`, because one node id can sit on many charts. On each tick the daemon gives it to the node's oldest live (running or sleeping) session. If nobody holds the node it goes up the `reportsTo` line on the chart's newest revision. A line that reaches the user keeps the row, durably, until someone takes the node; nothing tells the user it is waiting.

Re-addressing is not delivery. The row keeps its stamps, so the wake pass coalesces it with everything else for that session. A running session is not woken, and the row survives its next sleep and wakes it then. A bare `n:<node id>` row from an older binary names no chart: it moves only when exactly one chart has that node live, and never up a line.

### What can hold a wake

- **A budget** (see Budgets, in `enforce`) holds a wake without failing it: no attempt is used and no backoff starts. Its events stay ready with `refusalReason` `budget` in the wake log, and the
  next tick decides again, so a new UTC day or a raised budget wakes it by itself. The session page's Wake log shows such an event as *held: over budget* where it would read *waiting* (a `max_live` one as *held: node at maxLive*), the refusal detail as its tooltip.
- **A cap** applies only to a wake that needs a new session. Resuming the sleeping session takes no slot, so it is never checked. A **successor** answers to `maxLive` by the rotation rule above
  (a lineage is one slot, so the sleeper is not counted against itself), and a refused one resumes or fails with `refusalReason` `max_live` exactly as described there.
- `stopLaunchingAt`, `maxChildren`, `maxPerParent` and `maxShare` are not checked on a wake: the parent, the variant and the node's count do not change, and `stopLaunchingAt` is the
  reserve kept for this. The chart's newest revision decides. A human's Wake passes a budget, never a cap.

### Flows and `daemonAdvances`

A flow names the deterministic steps at one node. With `daemonAdvances` **true** (`engineering-v1`) the daemon records the READY and CLEAR approvals
and sends the OK, and wakes the node only on an exception (a red gate, a lost compare-and-swap, a moved tip, a step timeout); the Verifier still performs the merge. With
**false** (`marketing-v1`) the daemon advances nothing and the node's own session does each step.

## How to import a chart

A chart is a record with revisions in the workspace database; the file is the way in and out. All routes are under `/api/workspaces/:slug/org-charts`, take the
file's bytes as the body, and need a bearer token. Reading needs Viewer; importing, editing and picking need Maintainer in that workspace.

1. Open the shipped file from the package's `charts/` folder (or `packaging/charts/` in a source tree), and edit `user.principal` and any variant you lack.
2. **Dry run**: `POST /api/workspaces/:slug/org-charts/validate`. Nothing is stored. The answer is `{ "ok": true, "name", "wouldBeRevision", "created", "sha256" }`, or
   `{ "ok": false, "problems": [...] }` with one entry per problem.
3. **Import**: `POST /api/workspaces/:slug/org-charts/import`. A new name becomes revision 1. The stored bytes are exactly what you sent.
4. **Edit later**: `PUT /api/workspaces/:slug/org-charts/:name` writes the next revision (`?note=` records why). Revisions are append-only; a revision never rewrites an
   earlier one.
5. **Export**: `GET /api/workspaces/:slug/org-charts/:name/export` (`?revision=N`) returns the stored bytes. `GET .../org-charts` lists the workspace's charts and
   `GET .../org-charts/:name` shows one with its revisions and, per node, who holds it now and what it has spent today. Each chart row (the list entries and the `chart` header of `:name`) carries `chartId`, the numeric id that a session row's `orgChartId` refers to.
6. **Pick it** (only if you want it as the workspace default): `PUT /api/workspaces/:slug/org-charts/:name/default`; `{"default": false}` releases it. At most one chart is
   the default; picking another releases the first. Or set a plan's or task's `organisation` to the chart's name to use it for that work alone.

Importing never selects a chart. Until you pick one or name it on a plan or task, the workspace has no organisation and runs as before.

```sh
curl -sS -X POST -H "Authorization: Bearer <token>" --data-binary @charts/engineering-v1.json \
  "<daemon-url>/api/workspaces/<slug>/org-charts/validate"
```

### A chart that cannot be read

One top-level spelling of the format key is read: `kaarneOrgChart`. A stored revision, or a file, whose top level carries another key in its place (or none) is refused with
`kaarneOrgChart: is required (top-level keys found: ...)`, and a stored revision that is refused **governs nothing**, whatever its `enforcement` says: a launch is not checked
against it, its nodes, caps, budgets and question rulings do not apply, and a session launches `unassigned`. The launch itself is not refused; its response carries one
`chartWarnings` line, *chart <name> revision <N> cannot be read, nothing was checked: ...*, with the same refusal text. The newest revision decides, so a chart whose
newest revision is unreadable is unreadable even when an earlier revision parses.

Where it shows:

- `kaarne doctor`: the `org_charts` line is red when a workspace's default chart has a newest revision that does not parse, names the workspace, chart and revision, and
  prints a `fix:` line with the repair below.
- `GET /api/workspaces/:slug/org-charts` and the `chart` header of `GET .../org-charts/:name`: `readable` (`false` when the newest revision is refused) and
  `unreadableReason` (the refusal text, or `null`).
- The Organisation page: a banner on that chart, *Revision N cannot be read: nothing is enforced*, with the reason, and a *cannot be read* chip on its row.

To repair it:

1. Export the revision: `GET /api/workspaces/:slug/org-charts/:name/export?revision=N` (or the Organisation page's File view), and save the bytes.
2. Change the format key at the top level to `"kaarneOrgChart": 1` and nothing else, so the chart keeps its edits.
3. Dry run it: `POST .../org-charts/validate` with the file. It must answer `"ok": true`.
4. Import it as a new revision: `PUT .../org-charts/:name` (or `POST .../org-charts/import` with the same name). The unreadable revisions stay as they were; the new one is the newest and is read.
5. Check the chart is still what you meant to govern: `GET .../org-charts` shows `workspaceDefault` and `readable: true`; if the default was moved, `PUT .../org-charts/:name/default` picks it again. `kaarne doctor` is green again.

## Where you see it: the Group by → Org chart ordering

Plan GRAPH-BY-ORG. A chart is also a way to *order* the board, not a page of its own. The Orchestrator board's **Group by** has a third value,
**Org chart**, beside Workspace and Release → stage (one stored choice per browser). It draws the sessions on screen under the node of the chart that
governs their workspace, in three places:

- **Graph**: each node is a region, one column per chart level (Chief and Planner, then the Overseers, then the pools, then the checkers), with the user
  as a band across the top. The spawn edges are still drawn across the regions, so the delegation tree reads through the ordering.
- **Cockpit**: the Sessions tree gets one header per node, indented by its depth in the chart. A row names its lead (`↑ lead`), because it no longer
  sits under it.
- **Orchestrator › Sessions**: the Agent sessions table has its own **Group by None | Org chart**, with the same headers and a Reports to column.

**What a region shows.** The node's title and policy, `live / maxLive` with one square per slot, and its rules as chips: where it stops launching,
the per-parent and variant-share limits, a launch that needs an OK, and the day's budget against its warn share. A node that rules open questions says
"N to rule"; one with sleeping sessions says "☾ N sleeping · M ready"; the user band says how many questions wait for you. A node over its cap, near its
budget or at it gets a tinted frame and one line saying which. A node nobody sits on is its header alone. A node folds to its header and one dot per
session; the fold is kept per browser.

**Unassigned** is the last region, dashed. It holds the sessions this chart has no node for, each with its role word and the reason: launched with no
node in the chart, launched before the chart with no node counted, its node no longer in the chart, or bound to a chart that is not loaded. A session
from before the chart that the daemon does count on a node (see *Sessions that predate the chart*) sits on that node, marked unbound.

**Nothing is moved or stopped.** The ordering only decides where a card or a row is drawn. It never re-parents, stops or relaunches a session, and the
node shown is the one recorded at launch (or by an assign); editing the chart never rewrites it.

**With no chart** the board is today's. "Org chart" is drawn disabled, with a tooltip saying no chart governs the workspace; the Graph and the Cockpit
carry one info line that links to Organisation and can be dismissed. A stored Org chart opens as Workspace (None on the table) until a chart governs the
workspace, and is not rewritten.

## Where you see it

In the dashboard, as built by plan MENU-C. The three places below read only what the routes above serve: the chart list and the plan rows' `organisation`. A
task's own chart (step 1 of the resolution) is not served over HTTP, so none of them counts it.

**The Organisation page** (`#/orchestrator/organisation`, Orchestrator › Organisation in the menu). Without `?chart=` it is the workspace's chart list:
- A chip beside the title says what governs now: `no chart · the plain tree`, `N charts loaded, in use nowhere`, `<name> governs`, or `N charts govern`.
- Four tiles: *Charts in `<workspace>`*, *Workspace default* (name, mode, revision, how many plans inherit it), *Plans that pick a chart* (the plans whose
  `organisation` names one) and *Live under a chart* (sessions held on the governing charts' nodes today).
- **Charts.** Every chart is one row: name — kind · mode, what it governs, live / max, revision. The rows are in two groups. *Governing now* holds the charts picked
  by a plan, or the workspace default. *Loaded, in use nowhere* holds charts that change nothing until they are picked. When the plan list cannot be read, the
  second group is called *Loaded* instead. A row opens in place into a card. The card carries the chart's chips and, for a Maintainer, "make it the workspace
  default" or "release the default". It has four tabs: **Chart** (the nodes as an indented list with live / max, and a link to the full chart view at `?chart=`),
  **Edit** (the editor), **File** (the stored JSON, its revisions with sha256, a line diff, Download, Load a file) and **Governs n** (the plans under it). For a
  chart in use nowhere, the card ends with what picking it would change. "Load a chart file" (a Maintainer's) is on the section's header.
- **What governs what.** The active plans, grouped by the chart that governs them. The charts that plans pick come first and the workspace default last. Each
  row reads plan, chart and why: *the plan's own pick* or *inherits the workspace default*. The first three plans of each group are shown, then "+ n more". The
  section ends with the line "A task's own chart is not listed here."
- Last comes the resolution order: task → plan → workspace default → none.

**Configure › Orchestrator** (`#/configure?section=orchestrator`, the Orchestrator area's "⚙ Configure…" in the menu). The hub's Orchestrator panel has cards
into pages that already exist:
- *Organisation charts*, with the count, for everyone.
- *Roles and variants*: the workspace page's Agents panel, for an admin with a workspace in scope.
- *Running-session caps, gate and build* and *Harnesses and endpoints*: Settings, for an admin.
- *Reaping and session clean-up*: Orchestrator › Sessions. Select mode and reaping are an admin's.

The panel stores nothing of its own.

**The menu's slot.** The Organisation row of the side menu's Orchestrator area carries one line:
- `no chart`: the workspace holds none.
- `none in use`: charts are loaded, but no plan picks one and there is no default.
- the governing chart's name, when exactly one governs.
- `N charts`, when N govern at once.

The line comes from a read cached per workspace for 60 s (`web/views/orgGoverns.js`), so it can lag a pick or an import by up to a minute; the page itself is current
at once. A long chart name is cut with "…" and the full text is the row's title; how that row should behave at the narrow menu width is an open question.
In the 44 px strip the Organisation glyph is named Organisation; the slot is on its row in the Orchestrator area's fly-out.

The Orchestrator board shows the same answer in two places. Its glance strip has a *Governed by* tile (`no chart`, `none in use`, or the count, with the
names), which leads to the Organisation page. With *Group by* = Org chart and two or more charts governing, a line sits above the Sessions panel ("Two charts govern
at once: … One block per chart."), ending in a "what governs what →" link to the same page.

## Where the rules live

| Rule | Without a chart | With `engineering-v1` selected |
|---|---|---|
| At most 6 Overseers under the Chief | a standing memory the Chief applies by hand | `overseer.maxLive` 6, `stopLaunchingAt` 5 |
| At most 4 children per Overseer | the same memory | `overseer.maxChildren` 4 (the instance cap is 8; the lower wins) |
| At most half of the Overseers on Codex | a standing memory | `overseer` variant `codex`, `maxShare` 0.5 |
| Tier 2 questions go to the user | every question goes to the user | `chief.rules` is `tier1`; no node holds `tier2` |
| READY / CLEAR / OK between Verifier, Overseer and Chief | the Chief's turns | the flow at `overseer`, `daemonAdvances` true |

The memories stay the rule when no chart is selected; the chart is how a workspace that chooses one gets the same rule from data.
