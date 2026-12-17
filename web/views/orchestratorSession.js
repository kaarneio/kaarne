// SPDX-License-Identifier: AGPL-3.0-or-later
// session detail: transcript pane, tabs across
// every session open under the same work item, and a breadcrumb (root ›
// ... › parent delegation ancestry → work item → repo → turn count, the
// ancestry crumbs). Composes the two standalone components
// (orchestratorTranscript.js, orchestratorComposer.js) plus the board's
// own list route for sibling/breadcrumb/ancestry data — this file is the
// routed page shell around them, not itself meant for pop-out reuse (the
// pop-out reuses the pane/composer directly).
//
// The page BODY — transcript, build & logs, tool
// calls, evidence as panels, the collapsible header, the toolbar dock, the
// composer/resume panel, the polls and the teardown — lives in
// sessionView.js now. This file keeps the route shell: row fetch + workspace
// guard, crumbs, the sibling tab strip, the pop-out button.

import { api, friendlyMessage, ApiError } from '../api.js';
import { el, replace, notice, breadcrumb, scopeLabel } from '../dom.js';
import { pageHeader } from '../ui/page.js';
import { markSeen } from './orchestratorBoard.js';
import { sessionTabStrip, siblingSessions } from './sessionTabStrip.js';
import { mountSessionView } from './sessionView.js';
import { isAllScope } from '../ui/scope.js';
import { mountDeliveryAttemptsPanel } from '../ui/deliveryAttempts.js';
import { loadLaneRefs, laneRefNodeFor } from './boardLanes.js';
import { readKey } from '../ui/prefs.js';

// "Open in Kaarne window": pop this same session out into its
// own browser/OS window via window.open(), reusing orchestratorStandalone.js
// (the chromeless twin of this page) as the target. A named target
// (`kaarne-orchestrator-<id>`) means clicking this twice re-focuses the same
// popup instead of spawning duplicates, with no window reference or
// postMessage bookkeeping needed on this side.
//
// Size/position: a vertical secondary monitor is a main use case,
// hence a taller-than-wide default. left/top are omitted unless
// orchestratorStandalone.js's own beforeunload handler has already saved a
// previous position to this key — window.open's left/top are hints, not a
// contract (Chrome/Firefox both may ignore or clamp them, inconsistently
// across versions/platforms), so this is honestly best-effort, never a
// promise of pixel-perfect restoration.
const STANDALONE_RECT_KEY = 'kaarne.orchestrator.standalone.rect';
const STANDALONE_DEFAULT_SIZE = { width: 520, height: 900 };

// A native-debugger stack trace confirmed tao 0.35.3's own
// window-creation code (platform_impl::windows::window::init, resolving
// which monitor a requested position falls on) adds a small frame-thickness
// offset to the DPI-scaled physical position using CHECKED i32 addition —
// panics on overflow in debug builds, silently wraps in release. That
// physical value comes from this file's left/top (logical px * the target
// monitor's scale factor, cast to i32), so anything whose scaled value gets
// near i32::MAX (roughly 2.1 billion) can crash window creation outright.
// rect.left/top/width/height here are read back from localStorage
// (orchestratorStandalone.js's beforeunload handler saves window.screenX/Y/
// outerWidth/outerHeight, which are sane in practice) but nothing guarantees
// that forever — a manual edit, a future bug elsewhere, or a monitor
// arrangement change between saves could all leave something unsafe sitting
// in the key, and opening a session popup should never be able to crash the
// whole app regardless of what's stored client-side. Clamp to generous but
// bounded ranges: comfortably wider than any real monitor arrangement
// (including a vertical secondary monitor) while staying orders
// of magnitude below where the physical-pixel cast could approach i32
// overflow even at high DPI scale factors.
const MIN_COORD = -20000;
const MAX_COORD = 20000;
const MIN_SIZE = 200;
const MAX_SIZE = 8000;

function clamp(value, min, max) {
  return Math.min(Math.max(value, min), max);
}

// The
// breadcrumb used to have no notion of delegation lineage at all (only the
// work-item/scope crumbs below); this walks `row`'s own parentSessionId
// chain (falling back to spawnedBySessionId — same field, older name,
// its alias) to build "root › ... › parent," not just the immediate
// parent. Returns root-first, nearest-parent-last, excluding `row` itself;
// `[]` for a top-level/standalone session (nothing to show). Same cycle
// guard as sessionTree.js's own parentOf — a malformed/cyclic chain stops
// rather than hanging the tab.
//
// This used to look each ancestor up
// in `rows`, the whole workspace's session list fetched via `limit=all`
// just so THIS chain (and the siblings tabs below) could be built
// client-side; that cost ~580ms at 5,000 rows for a walk that, in
// practice, only ever needs a handful of specific ids (delegation depth is
// capped low — Machine-safety caps work, "V3" goal). Walking parentId via
// GET /api/agent-sessions/:id one hop at a time instead is at most a few
// cheap indexed single-row reads (bounded by the real depth of THIS
// session's own chain, never by how many sessions the workspace has ever
// recorded) — an ancestor a direct-link visitor has never otherwise fetched
// resolves correctly regardless of how "recent" it is, the same
// correctness the old limit=all fetch existed to guarantee, without
// scanning everything else to get there. A fetch failure (ancestor
// deleted, transient error) stops the walk early rather than failing the
// whole page — a partial breadcrumb is a fine degradation, a blank session
// page is not.
export async function ancestorChain(row) {
  const chain = [];
  const seen = new Set([row.sessionId]);
  let parentId = row.parentSessionId ?? row.spawnedBySessionId ?? null;
  while (parentId && !seen.has(parentId)) {
    seen.add(parentId);
    let parent;
    try {
      parent = await api.get(`/api/agent-sessions/${encodeURIComponent(parentId)}`);
    } catch {
      break;
    }
    chain.push(parent);
    parentId = parent.parentSessionId ?? parent.spawnedBySessionId ?? null;
  }
  return chain.reverse();
}

function standalonePopupFeatures() {
  let rect = {};
  try { rect = JSON.parse(readKey(STANDALONE_RECT_KEY) || '{}'); } catch { /* corrupt/missing -- fall back to defaults */ }
  const width = Number.isFinite(rect.width) ? clamp(rect.width, MIN_SIZE, MAX_SIZE) : STANDALONE_DEFAULT_SIZE.width;
  const height = Number.isFinite(rect.height) ? clamp(rect.height, MIN_SIZE, MAX_SIZE) : STANDALONE_DEFAULT_SIZE.height;
  const parts = [`width=${width}`, `height=${height}`, 'menubar=no', 'toolbar=no', 'location=no', 'status=no', 'resizable=yes'];
  if (Number.isFinite(rect.left)) parts.push(`left=${clamp(rect.left, MIN_COORD, MAX_COORD)}`);
  if (Number.isFinite(rect.top)) parts.push(`top=${clamp(rect.top, MIN_COORD, MAX_COORD)}`);
  return parts.join(',');
}

function openStandaloneWindow(sessionId) {
  const url = `${location.origin}${location.pathname}#/orchestrator/${encodeURIComponent(sessionId)}/standalone`;
  window.open(url, `kaarne-orchestrator-${sessionId}`, standalonePopupFeatures());
}

export async function render(container, ctx) {
  const sessionId = ctx.params[0];
  const workspace = ctx.state?.workspace;
  // Under "Show all workspaces" state.workspace stays the workspace the user came from, so the
  // cross-workspace guard below must not compare against it.
  const allScope = isAllScope(ctx);

  if (!workspace && !allScope) {
    replace(ctx.crumbSlot, breadcrumb([
      { label: 'Orchestrator', onClick: () => ctx.navigate('#/orchestrator') },
      { label: sessionId },
    ]));
    replace(container, pageHeader(ctx, { title: 'Session' }),
      el('p', { class: 'muted' }, 'Pick a workspace in the switcher — sessions are per-workspace.'));
    return;
  }

  let row;
  try {
    // This used to fetch the WHOLE
    // workspace list with `limit=all`
    // just to resolve this ONE known sessionId, specifically because the
    // list route's default 500-row recency bound could silently miss a
    // session nobody had touched in a while (a direct link). GET
    // /api/agent-sessions/:id is a direct indexed
    // lookup by id — correct regardless of recency, at a fraction of the
    // explicit-all cost (~580ms at 5,000 rows), and it never filters by
    // includeQuick at all (a bug fix in its own right: this used to need
    // includeQuick=1 to avoid 404ing a quick-chat session, same class as
    // quickChatTenant.js's own fix — the by-id route has no such
    // filter to begin with).
    row = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}`);
    // The list route's own `?workspace=` scoping is what used to keep this
    // page from resolving a session that belongs to a DIFFERENT workspace
    // than the one currently selected; the by-id route has no such scoping
    // (it's a raw id lookup), so that check moves here instead — same
    // "No session in this workspace" outcome a cross-workspace id used to
    // get from the old list-and-filter approach.
    if (!allScope && row.workspaceSlug && row.workspaceSlug !== workspace) {
      throw new ApiError(404, 'not_found', 'No such agent session.');
    }
  } catch (e) {
    replace(ctx.crumbSlot, breadcrumb([
      { label: 'Orchestrator', onClick: () => ctx.navigate('#/orchestrator') },
      { label: sessionId },
    ]));
    if (e instanceof ApiError && e.status === 404) {
      replace(container, notice('warning', `No session "${sessionId}" in this workspace.`));
    } else {
      replace(container, notice('critical', friendlyMessage(e)));
    }
    return;
  }
  markSeen(row.sessionId, row.updatedAt);

  // The strip lists the sessions of THIS
  // work item only (siblingSessions, sessionTabStrip.js); an ad-hoc / quick
  // session has no origin, so it gets no strip and no list fetch at all.
  // The ordinary DEFAULT-bounded (500 newest-updated) list is enough: a
  // decorative strip degrading to "the recently-active siblings" is an honest
  // trade-off, and `row` itself is always folded back in by the helper.
  const rowWorkspace = row.workspaceSlug ?? workspace;
  let siblings = [];
  if (row.origin && rowWorkspace) {
    try {
      const siblingRows = await api.get(`/api/agent-sessions?workspace=${encodeURIComponent(rowWorkspace)}`);
      siblings = siblingSessions(row, siblingRows);
    } catch {
      // Best-effort: a failed siblings fetch just means no tab strip, not a
      // broken page — the session itself already resolved above.
    }
  }

  const workItemLabel = row.origin ? (row.origin.title || row.origin.id) : 'Ad-hoc';
  // "root › ... › parent" ancestor crumbs slot in between the
  // Orchestrator root and the work-item/scope crumbs, each one clickable
  // into that ancestor's own session page. Empty for a top-level/
  // standalone session (depth 0) — same "absence is a normal answer" as
  // everywhere else this ancestry shows up, not a placeholder crumb.
  const ancestorCrumbs = (await ancestorChain(row))
    .map((a) => ({ label: a.title || a.sessionId.slice(0, 8), onClick: () => ctx.navigate(`#/orchestrator/${encodeURIComponent(a.sessionId)}`) }));
  replace(ctx.crumbSlot, breadcrumb([
    { label: 'Orchestrator', onClick: () => ctx.navigate('#/orchestrator') },
    ...ancestorCrumbs,
    { label: workItemLabel, onClick: () => ctx.navigate('#/orchestrator') },
    { label: scopeLabel(rowWorkspace, row.repo?.repoKey) },
  ]));

  // Tabs across every session sharing this work item — reopening the same
  // origin's other sessions without leaving the page (task 2's own ask).
  const tabs = siblings.length > 1
    ? sessionTabStrip({
        sessions: siblings,
        activeId: sessionId,
        onOpen: (s) => ctx.navigate(`#/orchestrator/${encodeURIComponent(s.sessionId)}`),
      })
    : null;

  const openWindowBtn = el('button', {
    class: 'btn btn-small', type: 'button',
    title: 'Open this session in its own window -- e.g. on a second monitor.',
    onclick: () => openStandaloneWindow(sessionId),
  }, 'Open in kaarne window');

  // The returned teardown stops the transcript pane's SSE loop, both 5 s
  // polls and any build tail stream — app.js forwards it to route() (live
  // tab) and tabs.js (a pinned tab's close). See sessionView.js.
  const teardown = mountSessionView(container, { row, ctx, surface: 'page', tabs, titleActions: [openWindowBtn] });

  // The delivery-attempts panel, right under the
  // session header. It stays hidden (and makes no request) unless the row says
  // unresolvedDeliveryAttempts > 0; with a count it GETs the list once and then
  // only ever acts on a click.
  const attempts = mountDeliveryAttemptsPanel({ sessionId: row.sessionId, api, initialCount: row.unresolvedDeliveryAttempts });
  container.insertBefore(attempts.element, container.children[1] ?? null);

  // An Overseer's page carries its lane's one-line card (branch, tip,
  // sweep state, due / stale chips) under the header -- the board's lane card (boardLanes.js laneRefCard). Only an
  // Overseer asks GET /api/lanes; a 404, an empty list or a session with no lane ref draws nothing, no error.
  if (/^overseer/i.test(row.role ?? '')) {
    const laneHost = el('div', { class: 'lane-ref-host' });
    laneHost.hidden = true;
    container.insertBefore(laneHost, container.children[2] ?? null);
    loadLaneRefs({ api }).then((feed) => {
      const card = laneRefNodeFor({ lead: row, workers: [] }, feed);
      laneHost.hidden = !card;
      replace(laneHost, card);
    });
  }
  return teardown;
}
