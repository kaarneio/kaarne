// SPDX-License-Identifier: AGPL-3.0-or-later
// A pop-out window stays
// a pop-out. The "Open in Kaarne window" pop-out is the bare route #/orchestrator/:id/standalone (app.js renders it with no
// shell). Every way to another session inside it — a child agent's chip or tree row (sessionView.js's openChild →
// ctx.navigate), a transcript iteration chip, a resume panel's successor link — targets the in-shell route
// #/orchestrator/:id, which used to turn the second-screen window into the whole dashboard (side menu, rails, every page).
// app.js's route() asks these helpers once per document whether this window is a pop-out (it was opened on a standalone
// route, or window.open named it kaarne-orchestrator-<id>), and in a pop-out rewrites a plain session route to its
// standalone twin in place (history.replaceState: no extra history entry, Back still returns to the previous session).
// The main window is never rewritten. Pure functions; nothing here touches the DOM.
//
// The content viewer has its own pop-out, the bare route
// #/view/standalone?src=… (ui/viewer.js's createViewer with nothing around it; its "Open in window" button window.open()s it
// under a kaarne-viewer-<hash> name and the size it remembered). The same two rules cover it: a window that started on that
// route (or carries that name) is a pop-out, and in it a #/view?… link — a folder entry, a document's local link — is
// rewritten to its #/view/standalone?… twin, so the window never becomes the dashboard.
import { readKey, writeKey } from './prefs.js';

const STANDALONE_RE = /^#\/orchestrator\/([a-z0-9-]+)\/standalone$/;
const SESSION_RE = /^#\/orchestrator\/([a-z0-9-]+)$/;
const VIEW_STANDALONE_RE = /^#\/view\/standalone(?:\?.*)?$/;
const VIEW_RE = /^#\/view(\?.*)?$/;
// The window.open() name orchestratorSession.js and boardPeek.js give a pop-out.
export const POPOUT_WINDOW_NAME_PREFIX = 'kaarne-orchestrator-';
// The window.open() name of a viewer window (viewerWindowName).
export const VIEWER_WINDOW_NAME_PREFIX = 'kaarne-viewer-';

// true when a document that first routes to `hash` (the route part, without ?scope=) in a window called `windowName` is
// a pop-out window.
export function startsAsPopout(hash, windowName = '') {
  const name = String(windowName ?? '');
  return STANDALONE_RE.test(String(hash ?? '')) || VIEW_STANDALONE_RE.test(String(hash ?? ''))
    || name.startsWith(POPOUT_WINDOW_NAME_PREFIX) || name.startsWith(VIEWER_WINDOW_NAME_PREFIX);
}

// '#/orchestrator/<id>' -> '#/orchestrator/<id>/standalone'; '#/view?src=…' -> '#/view/standalone?src=…' (the query rides
// along untouched); anything else (another page, already standalone) -> null.
export function standaloneTwin(hash) {
  const h = String(hash ?? '');
  const m = SESSION_RE.exec(h);
  if (m) return `#/orchestrator/${m[1]}/standalone`;
  return viewerStandaloneHash(h);
}

// '#/view?src=…' (or a bare '#/view') -> '#/view/standalone?src=…'; anything else, the standalone route included -> null.
export function viewerStandaloneHash(hash) {
  const m = VIEW_RE.exec(String(hash ?? ''));
  return m ? `#/view/standalone${m[1] ?? ''}` : null;
}

// One name per document, so a second click on "Open in window" brings that window forward instead of making another:
// kaarne-viewer-<FNV-1a 32 of the window's route, hex>. The name is for the browser; the shell labels its own windows.
export function viewerWindowName(standaloneRoute) {
  let h = 0x811c9dc5;
  for (const ch of String(standaloneRoute ?? '')) h = Math.imul(h ^ ch.codePointAt(0), 0x01000193) >>> 0;
  return `${VIEWER_WINDOW_NAME_PREFIX}${h.toString(16).padStart(8, '0')}`;
}

// ---- the viewer window's remembered size ----------------------------------------------------------------
// Its own key, not the transcript pop-out's: a document wants a different default shape than a 520 x 900 chat column.
export const VIEWER_WINDOW_RECT_KEY = 'kaarne.viewer.window.rect';
export const VIEWER_WINDOW_DEFAULT_SIZE = Object.freeze({ width: 960, height: 760 });
const MIN_SIZE = 200;
const MAX_SIZE = 8000;
const MAX_COORD = 20000;
const clamp = (v, lo, hi) => Math.min(hi, Math.max(lo, v));

// The window.open() features string: the remembered size (and place, when one was saved), else the default size.
// `storage` is a Storage (localStorage) or null.
export function viewerWindowFeatures(storage) {
  let rect = {};
  try { rect = JSON.parse(readKey(VIEWER_WINDOW_RECT_KEY, { storage }) || '{}') ?? {}; } catch { /* corrupt or missing: the defaults */ }
  const width = Number.isFinite(rect.width) ? clamp(rect.width, MIN_SIZE, MAX_SIZE) : VIEWER_WINDOW_DEFAULT_SIZE.width;
  const height = Number.isFinite(rect.height) ? clamp(rect.height, MIN_SIZE, MAX_SIZE) : VIEWER_WINDOW_DEFAULT_SIZE.height;
  const parts = [`width=${width}`, `height=${height}`, 'menubar=no', 'toolbar=no', 'location=no', 'status=no', 'resizable=yes'];
  if (Number.isFinite(rect.left)) parts.push(`left=${clamp(rect.left, -MAX_COORD, MAX_COORD)}`);
  if (Number.isFinite(rect.top)) parts.push(`top=${clamp(rect.top, -MAX_COORD, MAX_COORD)}`);
  return parts.join(',');
}

// The viewer window saves what it is when it closes; `win` is its window, `storage` its localStorage.
export function saveViewerWindowRect(win, storage) {
  try {
    writeKey(VIEWER_WINDOW_RECT_KEY, JSON.stringify({ width: win.outerWidth, height: win.outerHeight, left: win.screenX, top: win.screenY }), { storage });
  } catch { /* storage full or disabled: the size memory degrades, nothing else does */ }
}

// The pop-out route of one session.
export function standaloneHash(sessionId) {
  return `#/orchestrator/${encodeURIComponent(sessionId)}/standalone`;
}
