# The phone page (`web/m.html`)

Plan 81, "The Mobile Channel", task M4. A second, small entry page on the same
dashboard origin: five tabs (Home, Inbox, Questions, Plans, Ask AI) laid out for a
360 px touch screen, signed in with a **device token** obtained by typing a
pairing code. Design: `Vault/kaarne/Plans/Active/81 - The Mobile Channel…md`
(sections 4, 5, 5.9, "Rulings 2026-10-04").

**The look** (card ladder, S8 PHONE): see `web/README.md`, "The phone twin" in the card-system section —
the S8 block at the end of `m/style.css` and the phone ladder L0–L4.

This folder is the **shell**. The five page modules (`inbox.js`,
`notifications.js`, `questions.js`, `plans.js`, `ask.js`) are stubs; M5 and M6
fill them in and edit only their own files.

## Run it

Buildless, like the dashboard: plain ES modules, no npm.

```
cd web
python -m http.server 8780        # or web\run-mock.bat
```

Open `http://localhost:8780/m.html`. With no daemon behind the origin the page
runs in **mock mode** (`api.js` `detectMode()`): GETs come from `web/mock/*.json`
and writes live in memory until the page is reloaded.

Mock pairing: the pairing page takes `ADMIN234` (the admin member, Devuser) or
`MEMBER23` (a non-admin member, Alex, `game-projects` only). Or skip pairing and
put a fixture device's token in the browser console (through the storage-key helper, which
writes the names the page reads, ui/prefs.js):

```
(await import('/ui/prefs.js')).writeKey('kaarne.m.deviceToken', 'kaarne_dev_mock_admin')    // or kaarne_dev_mock_member
```

`web/mock/devices.json` holds both devices. The mock refuses what the real
allowlist (doc 81 section 4.2) refuses: `403 device_scope` off the list, `403
forbidden` for a non-admin member on rule / Ask AI, workspace-scoped lists
narrowed to the member's memberships, five wrong codes → `429`, revoke → `401`.
Expiry is shown but not enforced in the mock. The two active rows carry
`expiresInDays` (1 and 8) instead of a fixed instant; `loadMockDevices()` turns
it into `expiresAt` at load, so a fixture date never goes stale. The revoked and
expired rows keep fixed past instants.

Mock handlers added to `web/api.js` (mock layer only): `POST /api/devices/pair`,
`GET /api/devices`, `POST /api/devices/pairings`, `POST /api/devices/:id/revoke`,
`GET /api/devices/self`, `POST /api/devices/self/forget`,
`GET /api/work/plans/:id/doc` (answers `{text}`), `GET /api/version`, and `GET
/api/me` for a device token. `GET /api/workspaces/all/notifications` already
existed.

### Narrow-viewport check (doc 81 section 6.3, manual)

Serve `web/`, open `m.html` in headless Edge at **360 × 740** and **412 × 915**,
and for every page take a screenshot and test
`document.documentElement.scrollWidth <= window.innerWidth`. The run for this task drove
Edge over CDP; its script, screenshots and `narrow-check.json` are in
`C:/Projects/ws/build/evidence/e1c676fb5cf64e37f16643ef6e562d7e/`. Plan 80 T6 replaces
this with a scenario file when it exists.

## Files

| File | Job |
| --- | --- |
| `../m.html` | viewport with `viewport-fit=cover`, same CSP as `index.html`, loads `style.css` (read-only) then `m/style.css` |
| `boot.js` | entry; installs `compat.js`, calls `start()` |
| `app.js` | hash router, tab bar, top bar, status sheet, poll, `ctx`; exports `start`, `parseRoute`, `detectFeatures` |
| `auth.js` | device token in `localStorage`, handed to `api.js` with `setToken()` before the first call; pair; `ctx.me`; the pairing form |
| `net.js` | the poll loop, connection states, retry schedule, error classes and wording; the event stream (`createEventStream`, `createSseParser`, `openEventStream`) and the poller's park / scoped-request hooks |
| `compat.js` | `AbortSignal.timeout` stand-in where the engine lacks it |
| `style.css` | all 360 px layout; nothing here is in `web/style.css` |
| `home.js` | `#/home`, the landing page: greeting + quote, what waits (3 rows, "all N"), Inbox / Notifications tiles, the workspace strip, "Going stale" (2 rows). Starts no poll: it reads what the module polls just fetched (api.js request cache) through `ctx.onPollSettled`, plus one `/api/work/plans` read per tick while it is open. What the device cannot read (sessions, build gates, index state, stale tasks) is left out with one sentence, never faked. The greeting bands and quotes are a copy of `web/views/overview.js` (a test fails if they drift) |
| `inbox.js` `notifications.js` `questions.js` `plans.js` `ask.js` | the page modules — see the contract below |

## The view contract (for M5 and M6)

Each view module exports

```js
export function render(container, ctx) { … }   // required; may be async; may return dispose() or {dispose}
export async function poll(ctx) { … }          // optional; runs on EVERY tick, mounted or not
```

Routes → module: `#/inbox`, `#/inbox/:thread` → `inbox.js` (`ctx.route.name` is
`inbox` or `thread`, `params.thread`); `#/feed` → `notifications.js`;
`#/questions(/:id)` → `questions.js` (`params.id`); `#/plans(/:id)` →
`plans.js`; `#/ask` → `ask.js`; `#/home` (also the target of an empty or unknown hash, of pairing and of a cold open) → `home.js`.

`ctx` (read it at use time; `ctx.me` is replaced on every tick):

| | |
| --- | --- |
| `ctx.me` | `{slug, label, isAdmin, workspaces:[{slug,label,canWrite}], device:{id,label,expiresAt}}` — the member this phone belongs to. Address the member's own inbox with `ctx.me.slug`; hide actions a non-admin may not take (the server refuses them anyway) |
| `ctx.route` | `{name, params, tab, hash}` |
| `ctx.workspace` / `ctx.setWorkspace(slug)` | the workspace chosen in the status sheet (default: the first the member has) |
| `ctx.setBadge(key, n)` | `inbox` (unread thread messages), `feed` (unread feed items), `questions`, `plans`, `ask`. The Inbox **tab** shows `inbox + feed`; the two Inbox segments show their own. Call it from `poll()` so a tab you are not on stays current. An increase after the first poll buzzes where the browser can |
| `ctx.onPollSettled(fn)` | like `ctx.onPoll`, but `fn` runs after every module's `poll()` of the tick has finished (so it can read their cached requests); dropped on every route change. Home uses it |
| `ctx.setTitle(text)` / `ctx.setActions(node)` | top bar title and one action node (Resolve, New chat); both reset on every route change |
| `ctx.onPoll(fn)` | refresh the open page on the shared tick; returns unsubscribe; all dropped on route change |
| `ctx.report(err)` | the one way to show an error: 403 `device_scope` "Not available on the phone.", 403 `forbidden` "This needs an admin account.", 429 "Too many requests — wait a moment.", 401 → back to `#/pair`; identical messages are not repeated within 30 s |
| `ctx.navigate(hash)`, `ctx.refresh()`, `ctx.buzz()`, `ctx.connection()`, `ctx.features` | `features` = `{dvh, vibrate, abort, streamBody, liveStream}`; test one before using it |

A `poll()` or `onPoll` callback that throws is classified by `net.js`: 401 →
pairing, no answer → offline banner and the 2 / 5 / 15 / 30 s retry, 429 →
back-off, anything else → a toast.

## Reuse (doc 81 section 5.9, Q3 ruling)

Used by import, none edited:

| Component | Where it is used here |
| --- | --- |
| `web/api.js` — `api`, `ApiError`, `friendlyMessage`, `setToken`, `clearToken`, `detectMode`, `clearRequestCache`, the mock layer | `auth.js` (pair, `/api/me`, forget), `net.js` (error wording), `app.js` (`detectMode`, version row) |
| `web/dom.js` — `el`, `replace`, `icon`, `notice`, `fmtAgo`, `fmtDate` | every file; `icon` for the tab bar (`mail`, `help`, `clipboard`, `hub`); `notice` in the pairing form; `fmtAgo` / `fmtDate` in the status sheet |
| `web/ui/states.js` — `loading`, `emptyState`, `errorNotice` | "Connecting…", the five stubs, a view that throws |
| `web/ui/dialog.js` — `modal`, `confirm`, `toast` | status sheet, the Forget confirmation, the 403 / 429 messages |
| `web/ui/form.js` — `form`, `field` | the pairing form |
| `web/ui/prefs.js` — `pref` | token, device name, workspace, theme (`kaarne.theme`, read only) |
| `web/buildInfo.js` — `buildLabel` | the status sheet's version row |
| `web/style.css` (read-only) | colours, `.btn`, `.card`, `.notice`, `.field`, `.modal-*`, `.ui-toast-*`, `.ui-empty-state` |

Not used, and why:

| Component | Why not |
| --- | --- |
| `ui/chips.js` (`chip`, `questionChip`), `dom.js` `badge` | `questionChip` renders `.sidebar-qbadge`, styled for the desktop sidebar link; a count over a tab icon needs its own position and size, which would mean editing `web/style.css`. `badge()` is a glyph + label status pill, not a counter. The tab and segment counters (`.m-tab-badge`, `.m-seg-count`) are rebuilt in `app.js` + `m/style.css`. `chip` is for M5 / M6 |
| `ui/card.js`, `list.js`, `page.js`, `panels.js`, `panelLayout.js` | the shell has no cards, tables, page headers or panels of its own; M5 / M6 decide for their pages |
| `dom.js` `breadcrumb`, `openModal` | the phone has a Back arrow and a bottom sheet; `modal` (the focus-trapping successor) is used instead |
| `web/app.js`, `tabs.js`, `sessionStore.js`, `orchestratorBar.js` | the desktop shell, importing it starts the whole dashboard. The phone has its own router |

Where the kit's own layout does not work at 360 px, `m/style.css` overrides it
(layout only): the modal becomes a bottom sheet and its close button 48 × 48; the
toast region sits above the tab bar at full width and its close button is 48 × 48;
`.btn` and text inputs are 48 px high with 16 px text. No component had to be
edited, so nothing needed to be reported to the Overseer.

## Avoided on purpose (so it runs on the Android phone and the Linux phone)

The Linux phone's browser (Sailfish, an older Gecko, version unknown) sets the
floor: nothing newer than `api.js` and `dom.js` already use.

- **JS:** no `Array.prototype.at`, `replaceAll`, `Promise.allSettled`, `structuredClone`, logical assignment, private fields. Every optional API goes through `detectFeatures()`: `CSS.supports('height','100dvh')`, `navigator.vibrate`, `AbortController`, `ReadableStream` (streamed fetch bodies — M6 tests `ctx.features.streamBody` before streaming the Ask AI transcript).
- **Dynamic `import()`:** used in exactly two places. `plans.js` and `ask.js` load `views/workShared.js`, `views/orchestratorTranscript.js` and `render/markdown.js` with `import()` the first time a page needs them, not at module load (`markdown.js` throws when evaluated under a minimal DOM stand-in, and `app.js` imports the page modules at start). `import()` is Gecko 67+, older than the `?.` / `??` that `api.js` already needs (Gecko 74), so it lowers no floor: a browser too old for `import()` cannot parse `api.js` either. It is syntax, so it cannot be feature-tested; everything else stays static (`boot.js` and `app.js` have static imports only).
- **`AbortSignal.timeout`:** `api.js` calls it on every request and it is newer than `AbortController`; `compat.js` supplies a stand-in only where it is missing.
- **CSS:** flexbox only (no grid, no flex `gap`), no nesting, no `:has()`, no container queries, no `min()` / `max()` / `clamp()`, no `inset`, no `aspect-ratio`. `100vh` first and `100dvh` as an override (`html.m-dvh`, set only after a feature test); `env(safe-area-inset-*)` always after a plain fallback line.
- **Not possible over plain HTTP** (not a secure context, doc 81 section 5.7): service worker, Notification API, install to home screen, wake lock. Badges, the page title count and a short vibration are all there is in stage 1.
- **No `EventSource`** (it cannot send the auth header); no hover, drag or double-tap; no `innerHTML`; the device token is never in a URL, a hash or a query string.
- **Icon for Ask AI:** `dom.js` has no chat glyph and may not be edited, so the tab uses the existing `hub` icon.

## Assumptions M2 / M5 / M6 / M7 should confirm

The mock is the spec for these shapes until the C++ routes exist; none of them is
fixed by doc 81:

- **The event stream is mock-proven only.** `GET /api/events` (doc 81 F9.3) is built by F9-1; until it is merged the real daemon answers 404 or 403 `device_scope` and the page stays on the poll without a toast or a retry. The only stream this code has run against is a fake server and the mock handler in `web/api.js`. **The check against the real route is left to F9-1's follow-up.**
- `GET /api/me` for a device adds `device {id, label, expiresAt}` (doc 81 section 4.2); this page polls it as the heartbeat (every 5 s while the Inbox or Questions tab is on screen and the link is fresh, 15 s otherwise), so a revoked device or a changed role shows within one tick.
- `POST /api/devices/pair` answers `{token, device {id,label,expiresAt}, principal {slug,label,isAdmin}}`; a wrong code is a 4xx, a lockout is `429`. The phone shows the phone wording for 429 and the server's text otherwise.
- `GET /api/devices` → `{devices: […]}`; `POST /api/devices/pairings` → `{code, expiresAt, principal}`; `GET /api/work/plans/:id/doc` → `{text}`; `GET /api/version` is the identity object `buildLabel()` reads.
- `ctx.workspace` is a client-side choice; Ask AI sends it as `workspace` and the server checks visibility.

## The live event stream

Where the page can read a streamed `fetch` body (`features.liveStream`: ReadableStream, TextDecoder, AbortController, fetch) it opens `GET /api/events?since=<cursor>` (doc 81 F9.3) and stops polling while that stream is live. Everything else keeps the poll, unchanged.

- **Modes.** `net.js` `createEventStream` has the states `connecting`, `live` (first byte seen), `retrying` (dropped: reopen after 2 / 5 / 15 / 30 s, the page polls meanwhile), `busy` (503, poll for the `Retry-After`, 30 s without one), `paused` (document hidden: closed; reopened with `since=` when visible) and `unsupported` (any other 4xx — the route is absent today, 404 or 403 `device_scope` — or a 200 that is not `text/event-stream`: asked once, never again, no toast, no retry timer). 401 sends the phone to pairing like the poll does.
- **Poll parked.** `createPoller` gained `setParked()`, `request(scope)` and a `scope` argument to `tick`. While the stream is live and the open page is covered by its events (Home, Inbox, Feed, Questions) the poll timer is cancelled; a failed event tick still retries on the 2 / 5 / 15 / 30 s back-off. Pages no event covers (Plans, Ask AI, one session, the session list) keep their poll while the stream is live. Unparking (stream dropped, busy, hidden, route change to an uncovered page) polls at once.
- **Per-kind tick.** `inbox` → the inbox module, `feed` → notifications, `question` → questions; Home's session list and its `onPollSettled` readers ride every event, and the open page's `onPoll` runs when its own view is one of the targets. `/api/me` (the revocation heartbeat) runs on every tick. Events in one chunk are merged into one tick; events that arrive during a tick are merged and run right after it. A `snapshot` runs the full tick.
- **The dot** reads the stream's last byte while live: fresh until `LATE_MS` (45 s) after it, late after; no byte for 60 s drops the stream and reopens it.
- **Status sheet** "Refreshes": `live`, `live; this page polls every N s`, or `polling every N s`; a page without the feature shows the old `every N s`.
- **Mock.** `web/api.js` `mockEventStream` / `mockEmitEvent`: a mock mutation that touches the Inbox, a question or the Feed emits the matching event, so mock mode shows the live path.
