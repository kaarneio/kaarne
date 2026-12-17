// SPDX-License-Identifier: AGPL-3.0-or-later
// The chromeless pop-out twin of orchestratorSession.js:
// same data-fetching (GET /api/agent-sessions/:id), same workspace guard, but
// NONE of orchestratorSession.js's sidebar/board chrome (no crumbs, no sibling
// tab strip) — this is what window.open() shows in the popup. The
// body is no longer a copy of the page's transcript + composer wiring; both
// surfaces mount sessionView.js's mountSessionView(), the pop-out with
// surface:'popout'. This file keeps what only a window has: the row fetch, the
// workspace guard, the unread mark, document.title and window-rect memory.

import { api, friendlyMessage, ApiError } from '../api.js';
import { el, replace, notice, breadcrumb } from '../dom.js';
import { markSeen } from './orchestratorBoard.js';
import { mountSessionView } from './sessionView.js';
import { ancestorChain } from './orchestratorSession.js';
import { isAllScope } from '../ui/scope.js';
import { standaloneHash } from '../ui/popout.js';
import { writeKey } from '../ui/prefs.js';

// Best-effort window-position memory: this
// popup is the only party that ever knows its own final size/position, so
// it saves them itself on unload — orchestratorSession.js's "Open in Kaarne
// window" button reads the same key next time it opens one. Plain
// localStorage, shared same-origin across windows automatically; no
// postMessage/opener bridge needed for this. Module-level (runs once per
// popup window, not once per render) so navigating the popup's own hash
// never piles up duplicate listeners.
const WINDOW_RECT_KEY = 'kaarne.orchestrator.standalone.rect';

function saveWindowRect() {
  try {
    writeKey(WINDOW_RECT_KEY, JSON.stringify({
      width: window.outerWidth, height: window.outerHeight,
      left: window.screenX, top: window.screenY,
    }));
  } catch { /* storage full/disabled -- position memory degrades, nothing else does */ }
}
window.addEventListener('beforeunload', saveWindowRect);

// The pop-out's breadcrumb row (null for a session with no parent).
async function ancestorCrumbs(row, ctx) {
  const chain = await ancestorChain(row);
  if (chain.length === 0) return null;
  const go = (id) => (ctx.navigate ? ctx.navigate(standaloneHash(id)) : (location.hash = standaloneHash(id)));
  const nav = breadcrumb([
    ...chain.map((a) => ({ label: a.title || a.sessionId.slice(0, 8), onClick: () => go(a.sessionId) })),
    { label: row.title || row.sessionId.slice(0, 8) },
  ]);
  nav.classList.add('standalone-crumbs');
  return nav;
}

export async function render(container, ctx) {
  const sessionId = ctx.params[0];
  const workspace = ctx.state?.workspace;
  // scope "all" keeps state.workspace at the workspace the user came from; the guard below is for
  // workspace/repo scopes only.
  const allScope = isAllScope(ctx);

  // No workspace switcher exists on this chromeless page to recover from a
  // missing selection (unlike orchestratorSession.js's picker prompt) —
  // state.workspace is restored from localStorage (app.js's restoreContext,
  // same key across every window of this origin), so this only fires for a
  // popup opened before any window ever picked a workspace.
  if (!workspace && !allScope) {
    replace(container, notice('warning',
      'No workspace selected in this browser yet — open this session once from the main kaarne window first.'));
    return;
  }

  let row;
  try {
    // Same fix as orchestratorSession.js's
    // own copy of this comment: GET /api/agent-sessions/:id is a direct,
    // indexed lookup by id, correct regardless of recency and never
    // filtered by includeQuick to begin with, replacing the old
    // limit=all list fetch that existed
    // solely to resolve this ONE known sessionId.
    row = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}`);
    // Same cross-workspace guard as orchestratorSession.js's own copy —
    // the by-id route has no `?workspace=` scoping of its own.
    if (!allScope && row.workspaceSlug && row.workspaceSlug !== workspace) {
      throw new ApiError(404, 'not_found', 'No such agent session.');
    }
  } catch (e) {
    if (e instanceof ApiError && e.status === 404) {
      replace(container, notice('warning', `No session "${sessionId}" in this workspace.`));
    } else {
      replace(container, notice('critical', friendlyMessage(e)));
    }
    return;
  }
  // Same unread-tracking call orchestratorSession.js makes — a popup is
  // just another client reading/writing the same state, not a second
  // mechanism (task's own requirement 4: needs-input must stay visible to
  // the main window exactly as if the popup didn't exist).
  markSeen(row.sessionId, row.updatedAt);

  document.title = `kaarne — ${row.title || row.sessionId}`;

  // The pop-out is the SAME session view as the
  // in-shell page (panel kit, toolbar, build / tool-call / evidence panels,
  // live badges), mounted on surface 'popout' — lean by default (transcript
  // only, one-line header, no tab strip, horizontal toolbar) and with its own
  // layout key. The fixed 100vh .standalone-page column stays: it is the view's
  // host node (it gets the session-layout/session-view classes).
  const page = el('div', { class: 'standalone-page' });
  replace(container, page);
  const teardown = mountSessionView(page, { row, ctx, surface: 'popout' });
  // Do NOT await teardown.ready here: for a live session `ready` waits on GET /api/endpoints, and app.js's
  // 150 ms loading timer fires while render() is still pending — on a busy
  // session that would wipe the page this call had just mounted, leaving the
  // Loading card for good. The page (orchestratorSession.js) never awaited it
  // either: the composer slot fills in when it is ready, the rest of the view
  // is already live. A failed composer mount is logged, not turned into a
  // blank-page notice over a view that is otherwise working.
  teardown.ready.catch((e) => console.warn('[orchestratorStandalone] composer mount failed', e));

  // The way back up. A child opened in the pop-out stays in it (app.js /
  // ui/popout.js); its ancestors ("root › … › parent › this") are a breadcrumb above the view, each crumb that
  // ancestor's own pop-out view. Same walk as the in-shell page's crumbs (orchestratorSession.js's ancestorChain); a
  // top-level session has none and gets no crumb row. Best-effort: a failed walk leaves the view as it is.
  ancestorCrumbs(row, ctx).then((crumbs) => {
    if (crumbs && page.isConnected) page.insertBefore(crumbs, page.firstChild);
  }).catch(() => {});

  // The route is `bare` (app.js's routes table): route()'s bare branch never
  // calls a view's return value, so the view's own orphan guard (and the
  // window closing) is the cleanup. Returned anyway for callers that do.
  return teardown;
}
