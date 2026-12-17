# Kaarne dashboard (web/)

The localhost-served admin SPA designed in vault doc
number 11, the dashboard design (now under `Plans/Deprecated`). Buildless on purpose: plain ES modules, no npm, no
bundler, no framework. Every screen is editable with a text editor and a
browser refresh — the same argument `CMakeLists.txt` makes about Python build
steps, applied to the frontend.

## Running it

Two ways, same frontend code either way:

**Mock mode** — no backend at all, against `./mock/*.json` fixtures. Serve
this directory with any static file server (ES modules don't load over
`file://`):

```
cd web
python -m http.server 8780
# then open http://localhost:8780/
```

**Or double-click `run-mock.bat`** — same thing, zero typing: it starts the
server, opens your default browser, and stops the server when you close the
window. No Python knowledge, no terminal — for anyone (designers included)
who just wants to look at a screen without booting anything by hand.

**Live mode** — the real `kaarne.exe` HTTP server, real `/api/*`
(`src/kaarne/Mcp/ApiRoutes.cpp`), real data. From the repo root:
`scripts/dev/run-live-server.bat` — one click, starts `kaarne.exe` against this repo's
own `.kaarne/kaarne.db` and opens the dashboard in a browser. `MOCK` is
runtime-detected (`api.js`'s `detectMode()` probes `/api/me` at startup —
404 means no backend, anything else means a real one) — nothing to flip by
hand, and no "Mock data" pill appears once it's live.

Mock sign-in: any token works. Two special tokens exercise the failure
states — `revoked` shows the 401 message, `bootstrap` shows the first-run
"create the first admin from the console" screen. Mock mutations (create
workspace, add member, regenerate token, detach project) run against an
in-memory overlay and are lost on refresh; the "Mock data" pill in the header
says so.

Mock content: `GET /api/content/roots | dir | file` — what the content viewer
(`ui/viewer.js`) reads — are answered by `api.js` (`mockContent*`) as `src/kaarne/Mcp/ContentRoutes.cpp` answers them (64 KiB
text ranges, bytes whole, the one 404, 400, 413 / 415 with `size` / `maxBytes`). The files it "has" are the paths in
`web/mock/content.json`, served from `web/mock/content/`; add a row there to show another file. A test that needs a file too
large to keep in the repo (a document over the viewer's 1 MiB read) makes it itself and hands it in:
`mockKeepContentFile(path, textOrBytes)` (`api.js`), served by the same rules for that page load.

## Ground rules (from doc 11 — keep these true)

- **No `innerHTML`, ever.** Memory bodies and search results are
  agent-authored, untrusted input. All rendering goes through `dom.js`
  (`createElement`/`createTextNode`). The CSP in `index.html` is strict and
  must stay satisfiable without `unsafe-inline`.
- **Token in `sessionStorage`**, not `localStorage` — it dies with the tab.
- **No npm.** If components ever become worth it, the escalation is
  Preact + htm via an import map and a vendored file — not a toolchain.
- **`/api/search` must delegate to `Storage::search`** on the C++ side, never
  write its own SQL — otherwise the dashboard becomes a fifth (unscoped)
  query path.

## Layout

```
index.html        shell + strict CSP
style.css         all styling; light + dark are both selected sets
app.js            hash router + header/nav shell
api.js            fetch wrapper; MOCK switch; the whole mock layer
dom.js            element builder (textContent-only), formatters, badges
views/            one module per screen (doc 11, Part 7)
  connect.js      Screen 0 — token sign-in + bootstrap case
  workspaces.js   Screen 1 — list/create; slug immutable; delete disabled
  members.js      Screen 2 — members, one-time token panel, guard rails
  workspace.js    #/workspaces/:slug — the workspace page (plan WORKSPACE-SCOPE T5): hero tiles,
                   panels for Repos (register → pre-filled index command), Links,
                   Members & roles, Agents (settings/workspace.js), Vaults, Devices, Danger zone;
                   replaced projects.js. A member sees Repos/Links/Members/Vaults read-only.
  configure.js    plan WORKSPACE-SCOPE T4 — #/configure, the hub behind the side menu's
                   "⚙ Configure…": the Workspaces table (Open, Set as scope), the two
                   create forms, cards into members / devices / settings / Me; and
                   #/configure/links, "Vaults & links" (every workspace link, every vault repo)
  (Sessions group, plan WORKSPACE-SCOPE T7: the orchestrator board, bar, Sessions, Inbox page and rail
   sections, Notifications and the launch modal read the scope through ui/scopeRows.js — All = as
   before, a workspace = its rows, a repo = the board's/bar's sessions of that repo (threads,
   notifications and sitting records carry no repo, so a repo scope shows their workspace). The
   board's old ?focus= is the scope; "Show all workspaces" sets scope=all; the launch modal opens
   with the scope's workspace and repo selected, editable. A scope change re-renders the page via
   the router; the bar repaints on the shell repaint, the rail sections via scopeChanged() from route().)
  createForms.js  the "+ New workspace" / "+ New project" createCard forms, shared by the
                   Configure hub (the classic switcher panel that shared them is retired)
  search.js       Screen 4 — search + memories, read-only
  status.js       Screen 5 — health, journal mode, row counts, tasks
  atlas.js        the WebGL graph explorer
  browse.js       doc 21 Part 3 — the file card dashboard, reached from a
                   project row's "Browse files" link. List/Cards toggle,
                   version history, breadcrumb trail in the URL.
  workPlans.js    doc 27b — the plans board (status filter, progress from
                   task rows, "not decomposed" tag, supersession links)
  workPlanDetail.js  doc 27b — plan + ordered tasks + link chips into the
                   rest of the dashboard; blocks edges on both ends
  workTasks.js    doc 27b — flat cross-plan task list, open-first; todos
                   are rows with no plan chip
  workOverview.js #/work — the Work overview (the ledger is a panel of it; workOverviewData.js holds its pure half)
  workScope.js    not a view — plan WORKSPACE-SCOPE T6: the Work list pages (Plans, Tasks, Questions, Work overview) read
                   readScope() when they render: a workspace scope reads each feed with ?workspace=<slug>, a repo scope reads the
                   same and shows "Repo scope narrows nothing here — work is per workspace" (work rows carry no repo), All reads
                   GET /api/workspaces then each workspace and draws one section per workspace (an empty one collapsed to its
                   heading; the overview adds the tiles up and exports one ledger per workspace). A scope change repaints them
                   through route() — no subscription. The plan and goal detail pages do not read the scope.
  codeScope.js    not a view — plan WORKSPACE-SCOPE T8: the Code and Knowledge pages read the scope the same way. pageScope(ctx)
                   gives { shape, workspace, repo, repoPath }; pickWorkspace(ctx) is the "pick a workspace" state (one button per
                   visible workspace; a click is ctx.setScope) that Freshness, Journals, the Atlas, the Code overview and the Knowledge
                   overview's Journals panel show under All (Q3 = A). Search sends ?workspace= (under a repo scope
                   repo=<ws>/<key> instead — GET /api/search cuts to that repo server-side, so limits and pages count only its hits;
                   unknown repo = an empty page, a repo of a foreign workspace = 403) and its workspace selects are an override that writes the scope back; the Wiki lists the scope's
                   repos and opens a repo scope's repo; explorerHref(state) (api.js) opens a repo scope's repo, and under All the
                   Workspaces list.
  workShared.js   not a view — badges, link chips, edges and the status
                   PATCH control shared by the four Work screens
  inbox.js        the Inbox: per-user thread list
                   (#/inbox, open/unread first) + thread detail (#/inbox/:id,
                   chronological messages, reply box, resolve/reopen)
  orchestratorBoard.js  the Orchestrator board (#/orchestrator) on
                   the panel kit; three modes, below
                   (CKF-11: the only page of the graph and the Cockpit; #/graph and
                   #/cockpit open it in that Display)
  boardAttention.js  the "Needs you" panel: what waits for you (rows, threads,
                   questions, failed jobs) and the one derivation of it
  boardGate.js    the "Gate & build jobs" panel: slot, queue, jobs (train at
                   ~640 px, compact lines below), last verdicts
  boardLanes.js   Lanes: lane derivation, joins, the lane panel, the worker card
  boardTree.js    Cockpit: the pickable session tree
  boardPeek.js    Cockpit: the Peek panel for the picked session
  sessionBadges.js  the one badge rule a session row follows (board, tree, lanes)
  sessionStale.js STALE-SESSIONS — the board's collapsed per-lead "N stale" block for
                   rows the daemon flags `stale` (grey, no live controls)
  settings/sessionMaintenance.js  STALE-SESSIONS — Settings → Instance → Sessions
                   maintenance: the stale list + dry-run → confirm → purge
  sideMenu.js     the side menu as cards: the Workspaces card (the scope) and
                   one card per area of menuAreas.js, the area in use open (the only menu:
                   the flat link-list menu was retired, MC-4)
  gateLines.js    the bar's "Gate & build jobs" panel: the jobs of the
                   gate as lines; takes a host element and the jobs store
  buildLogTail.js the bar's "Build log" panel: the tail of one running
                   job, a chip per running job; takes a host element
buildJobsStore.js the ONE build-jobs feed of the page (GET
                   /api/build-jobs, one poll, many subscribers: the Sessions
                   line, the bar's Gate panel, the board's gate panel)
ui/               shared building blocks
  card.js         card(), statTile() and stateCard() — the state card (dot,
                   title, chips, one line) the bar's session cards use
  edgeHandle.js   the resize handle that shows near the pointer (±20 px,
                   nothing drawn at rest, a tab stop): menu, rail, bar
  scrollStrip.js  a line of cards that scrolls sideways with no scrollbar: the
                   wheel, keys, drag, the cut-off count (stripOverflow) and the
                   fade; the Sessions bar and the gate row's queue share it
  page.js         pageHeader(), and panelPage() — a page as a stack of panels
                   with its own stored layout (not the session view)
  panels.js, panelLayout.js  the panel kit: expanded / collapsed / hidden, solo
  appearance.js   the Appearance menu behind the header's Theme button
mock/             example responses = the response-shape spec for the C++ API
```

## The window — chrome, widths, stored keys

**Stored names.** Every key below is named by its spelling (`kaarne.…`, `kaarne-…`). `web/ui/prefs.js` holds the one
registry and the helper every reader and writer goes through (`readKey` / `writeKey` / `removeKey`, the `pref` /
`seenMap` wrappers, `storageEntries` for test seeds): the name is read, written and removed exactly as spelled, and a
`storage` event is that name's. A key stored under any other prefix is ignored: nothing reads, copies or deletes it
(a browser that holds settings under an earlier prefix starts from the defaults and signs in again once). Keys born
later (`kaarne.menu.areas.*`, `kaarne.needsYou.*`) are used by their exact name. A key set by hand (the mock's
`kaarne.mock.*` knobs, a fixture token) goes through the helper too, from the console:
`(await import('/ui/prefs.js')).writeKey('kaarne.mock.state', 'needs-you')`.

The window is cards on the page: the side menu, the content bar, the right rail
and the bottom bar are each a column of cards with `--chrome-gap` (14 px, 6 px
Compact) between the columns. The Appearance menu (header, "Theme ▾") sets, per
browser (all are preferences, not secrets):

| Key | Values (default first) | What |
| --- | --- | --- |
| `kaarne.theme` | `system`, `light`, `dark` | the theme |
| `‹old›.menu.style` | — | no longer read (MC-4 retired the flat link-list menu; MC-14 removed its CSS): the card menu is the only menu. A value stored by an older browser is neither read nor removed; `<html data-menu-style="cards">` is written by app.js at boot, and style.css keys the Rail background rules of the left rail on it |
| `kaarne.chrome.railBg` | `hidden`, `shown` | with `hidden` (the default) the rails have no background and the cards lie on the page; `shown` keeps the older tinted bars |
| `kaarne.chrome.cards` | `flat`, `shadow` | card shadows (only with the background hidden) |
| `kaarne.chrome.spacing` | `wide`, `compact` | the gap between the columns (only with the background hidden) |
| `kaarne.content.headers` | `always`, `hidden` | the panel headers of a page on the card system (below): every header drawn as the faint strip (background + radius), or a hairline under the header while expanded and the faint strip only while collapsed. Content only — `data-headers` on `<html>` is read by style.css's V2-BASE block under `.cards-v3` and by nothing in the chrome |

Layout and state keys (a panel's state is `expanded`, `collapsed` or `hidden`;
nothing is stored until the user changes something):

| Key | Holds |
| --- | --- |
| `kaarne.menu.areas.v2` | the side menu's areas (`views/menuAreas.js`): `{ v: 2, pinned, open, last }` — the areas pinned (the place only), every area drawn open, and the area of the last page. The build before the hybrid stored `kaarne.menu.areas.v1` (`{ v: 1, pinned, open, folded, last }`); it is read once into v2 and never written (the Workspaces card folds by its own key, below) |
| `‹old›.menu.layout.v1` | retired (MENU-C MC-7): which side-menu cards were collapsed. Read once, when neither areas key is stored, to pin and open the cards a user had left expanded beside a collapsed one; never written or removed |
| `kaarne.scope.v2` | the one scope: `all`, `<workspace>` or `<workspace>/<repoKey>` (`ui/scope.js`; the address carries it as `?scope=`, which wins over storage — `route()` strips it before matching routes and completes the address with `history.replaceState`) |
| `kaarne.scope.tree.collapsed` | the Workspaces card's switch: `1` folds the scope tree to the scope button and the badges row (the tree stays one click away in the picker and by the card header's switch), `0` shows the tree. A browser that stored nothing gets the card folded (MENU-C, MC-Q5 = A). Applies at every width |
| `kaarne.rail.layout.v1` | the right rail's panels, by id: `needs-you`, `pinned-tasks`, `quick-chat` (Ask AI), `notifications` (News), `inbox` (Threads), `search`, `agent-queries` — each one's state and weight (the rail, below) |
| `kaarne.page.<key>.layout.v1` | one per page built with `panelPage` |
| `kaarne.orchbar.collapsed`, `kaarne.orchbar.height` | the bar's session cards shown or not; their height |
| `kaarne.orchbar.panels.v1` | the bar's panels Gate & build jobs and Build log (`G`, `L`; Alt+click = only this one) |

Removed (T12b): the old keys `‹old›.workspace`, `‹old›.project` and `‹old›.scope`
(the menu's "All workspaces") are no longer read or written by anything; a browser
that still has them keeps them as inert data, and `kaarne.scope.v2` is the only
stored scope (with none stored, the page starts without a scope).
Other retired keys: `‹old›.orchbar.view` (list or tabs — the bar is one line of cards now),
`‹old›-rail-open` and `‹old›-rail-pinned` (the rail's accordion; read once to
seed `kaarne.rail.layout.v1`, never written again).

**The right rail (plan RAIL-NEXT, as built).** `views/rightRail.js` draws one rail, and every surface in it is a
kit panel (a "tenant"). `quickChatTenant.init()` builds the rail with Ask AI and puts the `lead` tenants that
`boot()` in `app.js` hands it before Ask AI, in the order given. The other tenants register after it. The order
from the top:

| # | Panel (id) | Module | Lead | Fit | Opens by itself |
| --- | --- | --- | --- | --- | --- |
| 1 | Needs you (`needs-you`) | `views/needsYouTenant.js` (card: `needsYouCard.js`) | yes | yes | on a new "Waiting for you" item, never in the first 5 s after load (RN-Q7 = A) |
| 2 | Pinned tasks (`pinned-tasks`) | `views/pinnedTasksTenant.js` | yes | yes | never |
| 3 | Ask AI (`quick-chat`) | `views/quickChatTenant.js` | — | — | — |
| 4 | News (`notifications`) | `views/notificationsTenant.js` | — | — | on a new unread item |
| 5 | Threads (`inbox`) | `views/inboxTenant.js` | — | — | on a new message |
| 6 | Search (`search`) | `views/searchTenant.js` | — | — | — |
| 7 | Agent queries (`agent-queries`) | `views/agentQueriesTenant.js` | — | — | — |

- **Lead** (RN-0): a tenant handed in through `quickChatTenant.init(…, { lead })` stands before Ask AI. A tenant
  added later is always added at the end. Under 600 px of rail height the kit keeps one panel open at a time, and
  the first panel is exempt from that rule. Since Needs you is the first panel, it stays open beside the one other
  open panel.
- **Fit** (`fit: true` on the tenant, `panels.js`): an expanded fit panel is as tall as its content, up to the
  share its weight would give it, and its body scrolls beyond that. It takes no weight, and no separator is drawn
  beside it, so nothing can resize it. An empty fit panel is just its header. The other panels share the rest of
  the rail by weight.
- Only `autoExpand` (rightRail.js) opens a panel without the user. It opens only a collapsed panel: never a
  hidden one, never a collapsed rail, and never while the focus is inside another open panel. A tenant that the
  stored layout has never seen starts collapsed.
- **Needs you** has no request and no timer of its own. It reads `attentionStore.js` (NY-1), which builds one
  "what waits for you" list for the app's lifetime from the feeds every page already runs: sessions, threads,
  build jobs, open questions, and the draft plans and pings of the notification feed. The open questions come from
  `questionsStore.js`, and the Orchestrator board's own attention feed subscribes to that same store (NY-5). With
  the board and the panel both open, that is still one questions read every 30 s. The panel has two tiers, "Waiting for you" and "Worth a look".
  The strip shows the "Waiting for you" count (RN-Q6 = A). Closed, the header says `N + M` or "nothing waits for
  you". A row opens a card where it stands, one card at a time. What the card can do depends on the item
  (`needsYouCard.js`, NY-3): an admin can answer a question or promote a draft plan; anyone can reply to or
  resolve a thread with the Threads panel's own view; a ping can be dismissed. Questions, draft plans and pings
  are no longer listed under News (NY-4).
- **Pinned tasks** draws the caller's pins with the board's own row and card (`workTaskRows.js`: `railTaskList`,
  each row on two lines). The newest pin is on top, there is no cap in the web, and one card is open at a time.
  The panel follows the scope (RN-Q3 = A). Closed, the header says `3 · only you see them`, plus `· 2 in other
  workspaces` when the scope hides some. With nothing pinned it says "nothing pinned"; against an older daemon
  with no pin routes it says "not available". The strip's number is how many of the pins drawn in the current
  scope changed since this browser last showed them (PIN-7). A task's `updated_at` is compared with the stamp
  kept for it under `kaarne.pinnedTasks.seen`. A fresh pin does not count.

**The two task stores.**

| Store | Holds | Requests |
| --- | --- | --- |
| `taskStore.js` (PIN-1) | task rows by id. `merge(rows)` keeps the newer `updated_at`, `changed(row)` takes the row a PATCH returned, and `subscribe(fn)` is told the ids that changed | none and no timer: the Tasks board, the plan page and the rail put in what they read or wrote, and each one repaints a task it shows when the store holds a newer row |
| `taskPinStore.js` (PIN-2) | the caller's pins `{ taskId, pinnedAt, task, plan, change, blockedBy }`, plus `loaded` / `available` / `notice` | one read at the first subscriber, then one every 30 s while the page is visible, and one catch-up read when it becomes visible again. `pin()` / `unpin()` draw the change at once and roll it back with a notice if the server refuses. The stores of one page (the rail's, the board's, a plan page's) form one group: a write that settles in one makes each of the others read once, straight away. Every read hands its `task` rows to `taskStore` |

This does not make the Tasks board live. It still reads its tasks once when it opens. What it learns now is
changes made in the same window, and changes that arrive with the pin read.

**The pin routes** (`src/kaarne/Mcp/ApiRoutes.cpp`, PIN-S2; mocked in `api.js` with the seed in
`mock/pinned_tasks.json`):

| Route | Answer |
| --- | --- |
| `GET /api/me/pinned-tasks` | `{ pins: [ { taskId, pinnedAt, task, plan, change, blockedBy } ] }`, newest pin first. `task` is the row `GET /api/work/tasks` serves. `plan` is `{ plan_id, title, status, goal_id }` or null. `change` is the task's newest change row or null. `blockedBy` is `[ { task_id, title } ]`. A pin on a task the caller can no longer see is left out of the list, but not deleted |
| `PUT /api/me/pinned-tasks/:taskId` | `{ taskId, pinnedAt }`. Pinning again returns the same answer, with the first `pinnedAt`. 404 for an unknown or invisible task (the same 404 for both). 409 `pin_limit` at the 201st pin (`Storage::kTaskPinLimit` = 200) |
| `DELETE /api/me/pinned-tasks/:taskId` | `{ taskId, pinned: false }`. Unpinning a task that is not pinned returns the same answer |

Any signed-in user can pin, a Viewer included, because a pin writes nothing about the task itself. The routes are
not on the phone's allowlist (`DeviceRoutes.cpp`). An older daemon answers 404, and the panel then says the list
is not available. The mock keeps its pin list in `sessionStorage` (`kaarne.mock.pinnedTasks`), so a reload keeps
it.

**What the rail keeps, and where.**

| Kept | Where | Keys / table |
| --- | --- | --- |
| the pins | per user, on the server (RN-Q1 = A) | table `task_pin` (schema step 138): `principal_id`, `task_id`, `pinned_at` = the first pin. Both keys `ON DELETE CASCADE` |
| the panels' state and weights, and whether the rail is collapsed and how wide it is | per browser | `kaarne.rail.layout.v1`, `kaarne-rail-collapsed`, `kaarne-rail-width` |
| which pinned task changes were seen (the strip's number) | per browser (no "seen" on the server) | `kaarne.pinnedTasks.seen` (task id → the `updated_at` last shown) |
| what Needs you treats as seen | per browser, the board's own stamps | `kaarne.sessionView.reportSeen` (reports), `kaarne.orchestratorBoard.gateSeen` (failed jobs); News: `kaarne.notifications.seen` |


**Widths.** Above 1100 px the menu is open (or its 44 px strip by the
collapse switch) and the rail shows beside the page. 801–1100 px: the menu is
the forced strip. 800 px and below: the menu is a drawer (cards over the dimmed
page), the right rail is not shown (search goes to the page, Inbox is its
page), and the bar spans the window with no instance figures. Nothing scrolls
sideways at 390 px except the graph canvas.

**The side menu (plan MENU-C, as built).** `views/sideMenu.js` draws it and
`views/menuAreas.js` says what it holds. First the "kaarne" row and the
Workspaces card (the scope). Then one card per area, in this order:

| Area | Pages (rows of the open card) | Slot (the one line of a closed area) |
| --- | --- | --- |
| Overview | none: a single row | none |
| Orchestrator | Board, Sessions, Organisation; footer "⚙ Configure…" (`#/configure?section=orchestrator`) | `N live` |
| Work | Releases, Changes, Plans, Tasks, Questions | `N questions wait` (attention colour), else the page names |
| Code | Explorer, Atlas, Freshness (the Git row of lane gitworks-web would be the last one) | the page names |
| Knowledge | Symbols, Memories, Sittings, Wiki, Journals | the page names |
| Threads | none yet: a single row; a page added to `THREADS_ITEMS` makes it expandable | `N unread` |
| Configure | Hub, Settings | `the hub` |

The Organisation row carries a slot of its own (MC-3, `views/orgGoverns.js`):
`no chart`, `none in use`, the governing chart's name, or `N charts`. It is
read from a per-workspace cache that is at most 60 s old, so it can lag a
chart change by up to a minute. Every slot is one line. A cut slot ends in "…",
and its title holds the full text.

Every area has the same columns: chevron, icon, name, slot, badge. Work, Code
and Knowledge also carry a ↗ to their overview page (Orchestrator's address is
its Board row, Configure's its Hub row). Overview and Threads leave the chevron column
empty, so every name starts at the same edge. The areas are drawn in one order
(MC-F9, the hybrid): Overview and Threads, then the pinned areas, then the
others, each group in the priority order Overview, Threads, Orchestrator, Work,
Code, Knowledge, Configure. A click on an area's line opens it or folds it in
place, pinned or not, and changes no address. The pin button ends the line of
every area that has pages, open or folded, and decides the place only: it moves
the area at once and opens and folds nothing. The state lives in
`kaarne.menu.areas.v2` (table above): `{ v: 2, pinned, open, last }`.
- `pinned`: the areas drawn after Overview and Threads, above the others.
- `open`: every area drawn open, pinned or not.
- `last`: the area of the last page painted.

An area stays open or folded on every page and after a reload until the user
changes it. A click on a pinned area's line folds it and keeps the pin. Getting
to a page of a folded area (a link, Back, the ↗, the strip's fly-out) opens that
area and closes nothing; a move inside the area, or a reload, changes nothing,
so an area in use that the user folded stays folded. On a first visit, with
nothing stored, only the area in use is open. A page that belongs to no area
(`#/status`, `#/kit`, …) is no move. No area changes place on a page switch.

At the three widths:
- 1440: the open menu as above.
- 1000: the forced 44 px strip, with one card per area. The card holds the area's
  glyph and, under every open area, the glyphs of its pages. The order is the
  open menu's. A click on a folded area's glyph opens a fly-out with the area's name,
  slot, ↗ and labelled rows. The same strip is drawn at 1440 when the user
  collapses the menu.
- 390: a drawer with the open menu's cards over the dimmed page. Rows are at
  least 40 px tall, and the whole menu fits without scrolling.

Two open questions concern what an area line shows, and the docs follow the
build until they are ruled:
- MC-Q9 (040fb2fc): the Work line shows both the slot `N questions wait` and a
  count badge, and at the 220 px menu width the slot is cut. Option A would drop
  the badge from the header.
- MC-Q10 (2831dfda): a long chart name in the Organisation slot is cut with "…",
  and the full name is in its title.

**What the Appearance options draw on the menu** (plan MENU-C §1.4). The C menu
adds no rule keyed on an option. Each value draws what it drew on the earlier
card menu.
- *Rail background* (`kaarne.chrome.railBg`, `data-rail-bg`). With Hidden, the
  default, the left rail is transparent and has no line. Every area is a card
  lying on the page, the "kaarne" row is a card too, and the content bar is a
  card set in by the gap. In the drawer there is no panel: the cards lie over
  the dimmed page. With Shown, the older bars come back: the rail has its
  surface and a line to the page, the "kaarne" row is plain, and the content bar
  is flush with a line under it. The area cards keep their hairline border, and
  the drawer is the surface panel. These rules are keyed on
  `data-menu-style="cards"` together with `data-rail-bg`. That is why app.js
  still writes the attribute.
- *Cards* (`kaarne.chrome.cards`, `data-cards`) acts only with Hidden. Shadow
  sets `--chrome-card-shadow`. Every area card, the Workspaces card, the
  "kaarne" row, every strip card and the content bar then carry the same
  shadow. With Flat they carry none. Two shadows never change: the fly-out's own
  shadow and the drawer's lift shadow.
- *Spacing* (`kaarne.chrome.spacing`, `data-spacing`) acts only with Hidden. It
  sets `--chrome-gap`: 14 px Wide, 6 px Compact. That gap lies between the menu
  and the page, and it is the strip's top padding. The open menu's cards gain
  the 8 px it gives back. The 6 px between two cards of the menu stays the same, and
  nothing inside a card moves.
- *Headers* (`kaarne.content.headers`, `data-headers`) draws nothing on the
  menu. It is read only under `.cards-v3` (V2-BASE), and no menu node sits
  under that class. Its two values give equal menu records.

**Scope** (plan WORKSPACE-SCOPE). One scope — `all`, `<workspace>` or
`<workspace>/<repoKey>` — says what every scoped page is about; `ui/scope.js` owns
it (`readScope`, `setScope`, `parseScope`). The Workspaces
card in the side menu is the scope tree (All → workspace → repo; the ✓ row is the
scope; the ⚙ on a workspace row opens its page; its header switch folds the tree to
the scope button), the same tree opens as a picker from the page's scope chip,
Ctrl+K and the 801–1100 px strip tile (a popover; a bottom sheet at 800 px and
below), and the ≤ 800 px drawer carries the card itself. The chip in a page header
names the scope the page is in (`All workspaces`, `kaarne`, `kaarne / mcp`) — or
`Instance` for the pages that are about the whole instance (Overview, one session,
Settings, Configure, Members, Workspaces, Status). The address carries the scope as
`?scope=` and wins over storage: `route()` strips it before matching routes, adopts
it, and completes an address that has none from storage with `history.replaceState`,
so a copied link always carries its scope; `kaarne.scope.v2` is the only thing stored.
Scoped pages read it when they render (a change re-renders through the router, no
subscriptions): work rows are per workspace (a repo scope shows the workspace's rows
with a hint), the code and knowledge pages, sessions, inbox and notifications narrow
by it (see `views/workScope.js`, `views/codeScope.js`, `ui/scopeRows.js`).
Routes it adds: `#/configure` (the hub behind "⚙ Configure…": the Workspaces table
with Open / Set as scope, the two create forms, cards into members, devices, settings
and Me), `#/configure/links` (Vaults & links) and `#/workspaces/:slug` (the workspace
page; it replaced the project page — repos, links, members, agents, vaults, devices,
danger zone).

**Named blocks of `style.css`** (each `/* NAME (plan N Tn) … */ … /* end NAME */`;
the chrome blocks lie in a row after PANEL-KIT): `PANEL-KIT`, `KIT-CARDS`,
`PAGE-TEMPLATE`, `APPEARANCE-MENU`, `EDGE-HANDLE`, `SIDE-MENU`, `RIGHT-RAIL`,
`ORCHBAR-STRIP`, `ORCHBAR-PANELS`, `WINDOW-WIDTHS` (width rules that belong to no
single block); beside them the session view's `SESSION-VIEW`, `LIVE-BADGES`,
`SESSION-VIEW-POPOUT`, `CHILDREN-STRIP`, `GIT-PANEL` and the board's `BOARD-SHELL`,
`BOARD-ATTENTION`, `BOARD-GATE`, `BOARD-COCKPIT`, `BOARD-LANES`, `BOARD-WIDTHS`.
A task edits its own block and the width rules in it; a rule outside it is
neither edited nor deleted.

**The session view keeps its layout.** Its composer is at the bottom of the
transcript with the panel buttons beside it, as before the chrome redesign; the new chrome
changes its colours and cards, not that arrangement.

## Card system (v3) — the content cards (plan UX-UPLIFT-V2)

One shared block, `/* V2-BASE — with the v3 amendment. APPEND-ONLY. */` at the end of
`style.css`, draws every content card of a page that opts in: the v2 ladder
and ten rules (labels §3/§4) with the v3 six rules on top (R1–R6). The block is the
source of truth; the original v2/v3 card specs are retired from the vault, and the
§ / R / H labels in the css comments are kept as stable labels. **The hook** is `panelPage({ v2: true })`
(`ui/page.js`): it puts `cards-v2 cards-v3` (`CARDS_V2_CLASSES`) on the page
root; a view that is not on panelPage puts the same two classes on its own root.
Never on `html`, `body`, the shell or a chrome node — so no rule of the block can
reach the side menu, the content bar, the right rail or the bottom bar (V2-BASE
§9). Nothing is on by default: a page that does not ask renders as before. Under
the classes: an L1 panel is transparent and its header a heading; a card that
holds cards is a **package** (transparent, its `h2` the heading); a leaf or child
card is `--surface` + a hairline on four sides + the corner shadow
(`--card-shadow`); an inset (`.inset`) is `--well`, borderless, with no 3 px bar
inside it (a notice in it becomes a glyph line); state is a 3 px bar on a card's
own edge, needs-you / working a glow on the shadow; a filter bar (`.fbar`,
`addFilterRow()`'s card — hook class `ui-filter-row`) is a strip. At most **one**
frame sits above any control. The **Headers** option above (`data-headers` =
`always` | `hidden`) styles only those panel headers. Tokens (`:root`, both
themes): `--faint --faint-strong --gap-top --gap-child --gap-row --well
--card-shadow` — defined there once (UX-UPLIFT-V2 S11 retired the identical
scoped copies `.rel-page` and `.orch-board-v2` carried; `.rel-page` keeps only its
own `--good-wash`). The reference is the kit's *Card system v3* section (`#/kit`).

**The depth rule.** Inside a `.cards-v3` root at most **one** frame (an ancestor
with 3+ visible border sides; a control around a control does not count) sits
above any control — card › control. A `.cards-v2`-only root allows two. The one
exception is the Graph canvas (pan / zoom): framed graph card › session node ›
chip = 2.
**R7 (the main child).** A panel is a transparent package, so every visible
child of a `.panel > .panel-body` is a framed card, holds one, is an inset /
strip / actions row, or is flat text; a table, a list, a tree or repeated rows
straight in the body is "bare content in a package" (S11b CARD-COVERAGE: give
the wrapper `surf` in the view — `task-list surf`, `chg-board surf`).

**The blocks.** V2-BASE is the system **plus** its slice sections: every page's
class-map lines live in a named block **nested inside** V2-BASE, before its end
marker, with ORCHESTRATOR-CARDS last. Nothing with a `.cards-v2` /
`.cards-v3` selector may follow `/* end V2-BASE */`. A slice block holds class-map
lines only (each restating the rule it maps), never a second copy of the rules.

| block (in file order) | routes | views |
|---|---|---|
| V2-BASE itself (tokens, the ten rules, R1–R6, Headers) | `#/kit` | `kit.js` |
| RELEASES-PAGES | `#/work/releases`, `#/work/goals/:id`, `…/stages`, `#/work/changes`, `#/work/changes/:id` | `workReleases.js`, `goalDetail.js`, `goalStages.js`, `changes.js`, `changeDetail.js` (root `.rel-page`) |
| GRAPH-CARD-LADDER | `#/orchestrator?mode=graph` | `sessionGraph.js` (root `.card.sg-root-card`) |
| THREADS-PAGE | `#/inbox`, `#/inbox/:thread`, a channel | `inbox.js`, `channels.js` (page mode) |
| CODE-PAGES | `#/code`, `#/repos/:id/browse`, `#/atlas`, `#/freshness` | `codeOverview.js`, `browse.js`, `atlas.js`, `freshness.js` |
| WORK-PAGES | `#/work`, `#/work/plans[/:id]`, `#/work/tasks`, `#/work/questions` | `workOverview.js`, `workPlans.js`, `workPlanDetail.js`, `workTasks.js`, `workQuestions.js` |
| SETTINGS-PAGES | `#/settings`, `#/settings/endpoints/:id`, `#/settings/workspace/:slug`, `#/configure[/links]` | `settings/index.js`, `settings/endpointDetail.js`, `settings/workspace.js`, `configure.js` |
| INSTANCE-PAGES | `#/overview`, `#/status`, `#/workspaces[/:slug]`, `#/members`, `#/connect` | `overview.js`, `status.js`, `workspaces.js`, `workspace.js`, `members.js`, `connect.js` |
| SESSION-PAGES | `#/orchestrator/:id[/standalone]` | `sessionView.js` (root `.session-view`) |
| KNOWLEDGE-PAGES | `#/knowledge`, `#/search`, `#/sessions[/:id]`, `#/wiki`, `#/journals[/:id]`, the trail | `knowledgeOverview.js`, `search.js`, `sessions.js`, `sessionDetail.js`, `wiki.js`, `journals.js`, `journalDetail.js`, `trail.js` |
| CARD-COVERAGE | the change page's merge chain, the Plans board's released line, post code blocks, the Gate panel (a root: job lists, train slots), row links as the Plans ladder's plan-title link (the row's colour, underlined on hover / focus — those leaf cards and the lanes origin line) (the leaf cards are `surf` in the views: Changes, change page, Sessions, Search, Journals, `#/team`) | `changes.js`, `changeDetail.js`, `sessions.js`, `search.js`, `journals.js`, `journalDetail.js`, `groupOverview.js`, `orchestratorBoard.js` |
| ORCHESTRATOR-CARDS (last) | `#/orchestrator?mode=lanes / cockpit` | `orchestratorBoard.js` (roots per panel; the gate panel is under none) |

Older blocks before V2-BASE (RELEASE-NESTED,
COCKPIT-BOARD / -EXTRA, PLANS-LADDER …) still draw what no slice re-states and stay
in place; the slices out-rank them under `.cards-v3`.

**The phone twin.** `web/m.html` reads `../style.css` (V2-BASE, read-only for the
phone) and its own `m/style.css`. The shell (`m/app.js`) mounts every view into
`.m-page` with `cards-v2 cards-v3`, so V2-BASE paints the kit's own nodes there;
the phone's `.m-*` classes are drawn by two blocks at the end of `m/style.css`:
**THREADS-PAGE** (the Threads twin: `m/inbox.js`, `m/notifications.js`) then
**S8 PHONE** (last). The phone ladder: L0 the page ·
L1 a heading over a list (Home panels, the Sessions groups, the Ask AI
transcript), unframed · L2 a leaf — `--surface` + hairline + `--r-sm` + the
corner shadow, its state a 3 px left bar · L3 an inset — `--well`, no border ·
L4 a row, a hairline between rows; a control keeps its own frame. Under the
file's old-browser rules: flexbox and margins, no `gap`, grid, `:has()`,
`min()/max()/clamp()`, every newer value after a plain fallback. The chrome
(`.m-topbar`, `.m-banner`, `.m-segments`, `.m-tabbar`) is outside `.m-page` and
never touched. Both stylesheets begin with `@charset "utf-8";` (no BOM).

**Where a new page goes.** (1) Opt in at the view root: `panelPage({ v2: true })`,
or `CARDS_V2_CLASSES` on a hand-built root — never on chrome. (2) Draw with the
generic hooks first (`.card`, `.surf`, `.inset`, `.card--state`, panels); a
class V2-BASE does not know gets a class-map line in a named block
`/* NAME */ … /* end NAME */` **inside**
V2-BASE, before ORCHESTRATOR-CARDS, every selector under `.cards-v3` (and the page root's
class). A phone page: the line goes in `m/style.css`'s PHONE-CARD-LADDER block.

**The vault template.** The V1 copies of `style.css` and `m-style.css` in the
vault's older template folders are a snapshot of these files at tip `c4735401` (RELEASE-NESTED) — before V2-BASE, every slice and the `@charset` line. Refresh both
from the merged tip after S11 (the vault README's "Refreshing" steps); the
current template is V6 (the vault SITE-MOCKUPS folder), not those copies.

## The Orchestrator board — two modes, one layout each

The mode toggle (key `kaarne.orchestrator.mode`; Graph is the default) switches whole
geometries. **Lanes is hidden** (it no longer fits the workflow; a replacement waits for
the org-chart work): the toggle is Graph | Cockpit, a stored `lanes` (or the long-gone `list`)
opens Graph and is rewritten by the next save, and `?mode=lanes` is not a link
target. `boardLanes.js` and the `layout.v1.lanes*` keys stay in the
tree, untouched, for the replacement to reuse or retire; the Lanes row below
describes the hidden geometry. Each geometry has its own panel set and so its own stored layout, per
browser. Nothing is stored until the user changes a panel.

| Mode | Geometry | Layout keys (`kaarne.orchestratorBoard.…`) | First run (no stored layout) | Group by (`groupBy`) |
| --- | --- | --- | --- | --- |
| Graph | one flow host, the page scrolls | `layout.v1.graph` | Needs you, Sessions open; Gate, Worktrees collapsed | Workspace, Release → stage, Org chart |
| Lanes (hidden) | the flow host plus a grid host of lanes | `layout.v1.lanes` (shared panels), `layout.v1.lanes.set` (the lanes, a dynamic set) | Needs you collapsed; every lane open; Gate open; Worktrees collapsed | — |
| Cockpit | fixed height, two stacks | `layout.v1.cockpit.main`, `layout.v1.cockpit.side` | Sessions (weight 2), Peek, Needs you, Gate open; Worktrees hidden | Workspace, Release → stage, Org chart |

**Group by** is one stored choice for both modes. **Org chart** (plan GRAPH-BY-ORG) orders the Graph into one region per chart node
and the Cockpit tree under one header per node; it is disabled, and a stored `org` reads as Workspace, while no chart governs the
workspace (`docs/org-chart.md`, *Where you see it*). The Agent sessions table on Orchestrator › Sessions has its own
None | Org chart (`kaarne.agentSessions.groupBy`).

**Widths.** The board answers to its own width, not the viewport's (the right
rail takes room without changing the viewport). A `ResizeObserver` on the board
root sets `data-board-width="wide|narrow"` (narrow under 820 px of board
width). Narrow, in every mode: toolbars show glyphs and badges only; table
columns marked `col-wide` are dropped; the gate draws compact lines (it also
does when its own panel is under ~640 px). Graph turns the kit's accordion on;
Lanes is one column with one lane open at a time (the shared panels are not
part of it); the Cockpit is one column (main over side), the dock along the
bottom, and Peek, Needs you and Gate take turns (Sessions stays). Narrow also
changes the first-run defaults — Lanes: the first lane only, Gate collapsed;
Cockpit: Peek collapsed. A stored layout always wins, and a resize never
rewrites one.

## Delivery attempts — the badge and the panel

A Codex session records each queued message as a delivery attempt; an
`uncertain`/`rejected` one blocks delivery until a human picks Retry or Discard
(`ui/deliveryAttempts.js`). Board rows (table and Cockpit tree) show a warning
chip "N to decide" from the session JSON's `unresolvedDeliveryAttempts` — hidden
at 0 and when the field is absent (a daemon older than F10), never an error, and
no new poll: the count rides on the rows the board already fetches. The session
page (`orchestratorSession.js`) mounts a panel under the header, only when the
count is > 0: one `GET .../delivery-attempts`, then one `POST .../resolve` per
click (both buttons of that attempt disabled while it is in flight); a 200 updates
the panel from the response, a 409/404 shows the message inline and re-reads the
list once, any other error shows inline and re-enables the buttons. Dispatch-begun
attempts are listed without buttons. Mock mode: sessions `deliv-pending` (3),
`deliv-race` (a 409 on the first click), `deliv-clear` (0) and `deliv-legacy` (no
field) in the `game-projects` workspace; fixtures `delivery_attempts__<id>.json`.

## Codex approvals — one permission UI for both harnesses (C6 follow-up)

A live Codex session holds its pending command / file-change / permissions /
elicitation requests in the daemon's session adapter (`GET
/api/agent-sessions/:id/codex-requests`, `POST .../:requestId/decide`, the latter
admin-only). They are shown in the **same** approve/deny block as Claude's permission
requests (`views/toolCallBlock.js` `createPermissionRequestBlock`, in the transcript),
counted by the **same** badge (the Transcript toolbar badge: one count = Claude +
Codex pending, the split in its tooltip: "3 to approve · 2 Claude · 1 Codex"), and
read by the transcript pane's **one existing permission tick**
(`pollPermissionRequests`, no new timer: the pane polls every family its session has
in that tick). What differs between the families lives in `lib/permissionFamilies.js`,
one adapter per family — Claude: rows, decisions allow/deny, body `{status}`; Codex:
handle `codex-approval-<n>`, per-request `decisions[]`, the `generation` token every
decide echoes, grant/scope and form content, a 409 that is never retried. The Codex
family exists only for an **admin** on a **running codex-harness** session
(`permissionFamiliesFor`): a Claude session, an exited one or a non-admin makes no
codex-requests call. A decide disables the buttons in flight; a **409 marks the block
"no longer pending", refreshes the feed once at once and is never re-sent**; any other
error shows its message on the block and re-enables the buttons; a Codex request that
leaves the list is marked "no longer pending". Permissions: nothing is pre-ticked,
Accept stays off until a grant is ticked. All displayed text is the agent's: text nodes
only. **Extension point:** a family is `registerPermissionFamily(id, {label, applies,
create})` — user-input questions (`item/tool/requestUserInput`) become
a third family plus a payload mapping, not a second poller, panel or badge; a request
kind with no mapping (`userInput` today) renders read-only, no buttons. Mock mode:
session `codex-approvals` (game-projects), fixture `codex_requests__codex-approvals.json`
(a request ending `-stale` 409s once). The Tauri shell loads this same app: no
desktop-specific code.

## The mock folder is the API spec

Each file is the exact response shape the C++ `/api/*` implementation should
produce (doc 11, Part 9). Error responses:
`{ "error": { "code": "...", "message": "..." } }`; `GET /api/me` against a
database with zero principals returns **401 with code `no_principals`** (the
bootstrap signal).

Building the screens surfaced four routes Part 9's sketch is missing; they are
implemented in the mock layer and flagged with comments in `api.js`:

1. `PATCH /api/principals/{slug}` — Screen 2 needs an `is_admin` toggle and
   the sketch has no route that can carry it.
2. `GET /api/repos/{id}/files?q=&page=` — Screen 3's flat, searchable,
   paginated path list (the honest substitute for a file tree).
3. `GET /api/repos?workspace=none` — the "Unassigned" list that detached
   projects land in.
4. `PUT /api/workspaces/{ws}/members/{slug}` is treated as an **upsert** —
   it also *adds* a membership, which is how Screen 2 grants a member access
   to a second workspace.
5. `GET /api/repos/{id}/file?path=&blob=` and
   `GET /api/repos/{id}/file/history?path=` (doc 21 Part 2) — current and
   historical file content for `browse.js`. The mock enforces the same
   blob-reachability rule the real handler must: a `blob` id not in that
   file's own history is refused, not silently served from another file.
   Fixture content only exists for a handful of paths in
   `mock/filecontents__1.json`; every other tracked path 404s the content
   route the same way an untracked path would.
6. The five `/api/work/*` routes (doc 27b — the Work surface; these fixtures
   ARE the contract 27a's C++ routes implement, written before the backend
   per doc 28's pairing rule). Column names and enums are verbatim from
   doc 27 Part 3; everything else here is this mock's proposal, flagged for
   backend review:
   - `GET /api/work/plans?status=` → `work_plans.json`: bare array of plan
     rows. Each row adds two non-column fields the board needs:
     `task_counts: { total, done }` and the plan's own `work_link` rows
     inline as `links` (each link row carries all five PK columns plus a
     denormalized `target_label` for display — the server is expected to
     join for it).
   - `GET /api/work/plans/{id}` → the `{ plan, tasks }` envelope documented
     by `work_plans__p-27b.json` (tasks ordered by `ordinal`, links inline
     on both). The mock *composes* this same shape from the two row fixtures
     so browser PATCHes stay coherent; the exemplar file is the checked-in
     contract, not the mock's data source.
   - `GET /api/work/tasks?plan=|status=|target=` → `work_tasks.json`: bare
     array of task rows with `links` inline. `plan=none` selects parentless
     todos; `target=<target_kind>:<target_id>` is the proposed format for
     "everything touching X" (bare values default to `file`).
   - `PATCH /api/work/tasks/{id}` with `{ status?, close_note? }` → the
     updated task row. `blocked` without a `blocks` edge (either end) or a
     note is refused with code `blocked_needs_edge` — the same rule
     WorkStore enforces.
   - `GET /api/work/ledger` → `work_ledger.json` verbatim: the generated
     Status Ledger successor (`generated_at`, per-plan status + progress +
     open tasks, `punch_list` = tasks `shared_gap`-linked to N plans,
     `todos`, `recently_closed`). The optional generated vault file
     (doc 27 Part 5 Q5) consumes this same aggregation.
