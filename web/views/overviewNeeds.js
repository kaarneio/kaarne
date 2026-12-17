// SPDX-License-Identifier: AGPL-3.0-or-later
// The Overview's "Needs you" section: the rail panel's list at page width.
//
// The section is a panel with
// its own header bar above the box (the live panel, web/ui/panels.js addItem: .panel-header over
// .panel-body — nothing here draws a header). The header's summary says "18 wait for you · 64 do not" and follows the filters; no
// count badge stands beside the title. The box starts with the tools row (the hint at the left) and holds the same list the rail
// draws, built by the same functions (needsYouRows.js listNode: filter bar, sections, rows, foot line). A row opens into the child
// card of its kind (needsYouCard.js cardNode) where it stands. The container rule of the list's style makes a row one line at page
// width and two lines in a narrow column.
//
// It reads attentionStore's snapshot and the same per-browser choices as the rail (needsYouView.js createNeedsYouPrefs): a fold, a
// filter, a quiet kind or a "seen" set on one list is the other's, at once (onPrefsChange tells every list of the page). It makes no
// request of its own and has no timer; a card's act asks the questions store to refresh, as the rail's does. The questions store is
// subscribed to for the options a question card draws.
//
// createOverviewNeeds() takes its store, prefs and the readers of the page as arguments, so a test drives it without the page.

import { el, replace } from '../dom.js';
import { attentionStore } from '../attentionStore.js';
import { questionsStore } from '../questionsStore.js';
import { getRows as sessionRows } from '../sessionStore.js';
import { viewOf, createNeedsYouPrefs, onPrefsChange } from '../needsYouView.js';
import { cardNode, actionKind } from './needsYouCard.js';
import { listNode } from './needsYouRows.js';
import { summaryText, withHeld } from './needsYouTenant.js';
import { NOTIFY_ATTR } from '../ui/notifyTab.js';

export const PANEL_ID = 'needs';
export const PANEL_TITLE = 'Needs you';
/** The tools row's hint (the plan page's own words for its list of lines). */
export const HINT = 'one line each · click a row to open it';

/**
 * The hash a row's "Open" link goes to (the target the row had as a link before the rework): a thread's own thread, any other
 * item's href. Null when the item has no hash target (the folded Ask AI row).
 */
export function rowHref(item) {
  if (item?.open?.thread) return `#/inbox/${encodeURIComponent(item.open.thread)}`;
  return typeof item?.href === 'string' && item.href.startsWith('#/') ? item.href : null;
}

// What the box shows, as a string: a repaint is skipped when nothing it shows has changed (a delivery that brings the same items
// must not take the focus away from a row or remount an open card).
function signature(view, openId, heldId, wsOf = () => '') {
  const row = (i) => [i.id, i.kind, i.title, i.fullTitle, i.who, i.now, i.at, i.href, i.lane?.key, wsOf(i)];
  return JSON.stringify([
    view.sections.map((s) => [s.key, s.open, s.quiet, s.countText, s.rows.map(row), s.groups.map((g) => [g.key, g.count])]),
    view.kinds.map((k) => [k.key, k.count, k.hidden, k.quiet]), view.lanes.map((l) => [l.key, l.title]),
    view.lane, view.onlyMe, view.badge, view.everything, view.footLine, openId ?? null, heldId ?? null,
  ]);
}

function findItem(view, id) {
  if (!id) return null;
  for (const s of view?.sections ?? []) { const hit = s.rows.find((i) => i.id === id); if (hit) return hit; }
  return null;
}

/**
 * The section's controller.
 * @param {object} o
 * @param {object} [o.store] attentionStore: subscribe(fn) tells fn({ needs, look, more }) at once and after every change
 * @param {object} [o.prefs] createNeedsYouPrefs(): the reader's choices, the rail's own
 * @param {object|null} [o.questions] the questions store (the rows a question card's options come from); null: none
 * @param {(id: string) => object|null} [o.session] a session row by id (a card's "launched by"); no request
 * @param {() => number} [o.now]
 * @param {(view: object) => void} [o.onView] told the view after every recompute (the page sets the header's summary and the toolbar's number)
 * @param {(slug: string) => Node|null} [o.workspaceChip] NYS-K1: the chip a row draws after its title for the workspace it is about
 *   (the page's own wsChip, with the workspace's label); the store's workspaceOf(item) says which workspace, '' = none, no chip
 */
export function createOverviewNeeds({
  store = attentionStore,
  prefs = createNeedsYouPrefs(),
  questions = questionsStore,
  session = (id) => sessionRows().find((r) => r?.sessionId === id) ?? null,
  now = () => Date.now(),
  onView = () => {},
  workspaceChip = () => null,
} = {}) {
  let snap = { needs: [], look: [], more: [] };
  let view = viewOf(snap, prefs.load());
  let container = null; // the panel body while mounted
  let started = false;
  let offs = [];
  let openId = null; // the one card open, by item id
  let cardState = null; // the open card, kept across repaints: { id, parts }
  let held = null; // a thread whose card is open after it left the list by being read
  let acted = null; // the id of a thread whose reply or Resolve went through from its card; gone at the next delivery
  let questionRows = [];

  const drawn = () => withHeld(view, held);
  const workspaceOf = (item) => store.workspaceOf?.(item) ?? '';
  const rowChip = (item) => { const slug = workspaceOf(item); return slug ? workspaceChip(slug) : null; };

  // The view is re-read from the snapshot and the reader's choices. `arrive` is true for a delivery of the store.
  function recompute({ arrive = false } = {}) {
    const before = findItem(drawn(), openId);
    view = viewOf(snap, prefs.load());
    if (held && findItem(view, held.id)) held = null; // waiting again: the list's own row
    if (acted && arrive) {
      if (held && held.id === acted) held = null;
      if (openId === acted) openId = null;
      acted = null;
    }
    if (openId && !findItem(view, openId) && !(held && held.id === openId)) {
      // The open item left the list. A thread leaves it by being READ: its card stays open until the reader closes it (the rail's
      // rule). Any other item's card closes.
      if (arrive && before && actionKind(before) === 'thread') held = before;
      else openId = null;
    }
    onView(view);
    repaint();
  }

  function dropCard() {
    cardState?.parts.destroy?.();
    cardState = null;
  }

  // The card of the open row, built once per open card: a repaint of the list around it keeps it (a reply box is not remounted).
  function cardFor(item) {
    if (cardState && cardState.id === item.id) return cardState.parts.node;
    dropCard();
    cardState = {
      id: item.id,
      parts: cardNode(item, {
        session,
        rows: () => questionRows,
        afterAct: () => questions?.refresh?.(),
        onActed: () => { acted = item.id; },
        onSeen: seen,
      }),
    };
    // The card's own links to the target ("Open on the Questions page", "Open the Plans board", "Open session") are notification
    // targets here too: a plain click follows the "Open notifications in a new tab" preference.
    for (const a of cardState.parts.node.querySelectorAll?.('.ny-open') ?? []) {
      if ((a.getAttribute?.('href') ?? '').startsWith('#/')) a.setAttribute(NOTIFY_ATTR, '1');
    }
    return cardState.parts.node;
  }

  function repaint() {
    if (!container) return;
    if (!openId) dropCard();
    const v = drawn();
    const sig = signature(v, openId, held?.id ?? null, workspaceOf);
    if (container.dataset.sig === sig) return;
    container.dataset.sig = sig;
    // The focus is kept on the control that had it (a row, a filter, a section line): the new box has the same data-focus key.
    const doc = container.ownerDocument;
    const key = doc?.activeElement && container.contains(doc.activeElement) ? doc.activeElement.closest?.('[data-focus]')?.dataset.focus : null;
    replace(container, boxNode(listNode(v, {
      list: 'p', openId, heldId: held?.id ?? null, now: now(), cardFor, chip: rowChip, link: rowHref,
      on: { open: toggle, fold, quiet, onlyMe, lane, kind },
    })));
    if (key) for (const n of container.querySelectorAll('[data-focus]')) { if (n.dataset.focus === key) { n.focus(); break; } }
  }

  // One card at a time; the focus stays on the row.
  function toggle(id) {
    openId = openId === id ? null : id;
    held = null;
    repaint();
    if (!container) return;
    for (const row of container.querySelectorAll('.nx-r')) {
      if (row.dataset.id === id) { row.focus(); break; }
    }
  }

  // The reader's choices: kept (the others of the page are told), then drawn.
  function fold(key, open) { prefs.setFold(key, open); recompute(); }
  function quiet(key) { prefs.toggleQuiet(key); recompute(); }
  function onlyMe(on) { prefs.setOnlyMe(on); recompute(); }
  function lane(key) { prefs.setLane(key); recompute(); }
  function kind(key) { prefs.toggleHidden(key); recompute(); }
  function seen(id) {
    prefs.markSeen(id);
    if (openId === id) openId = null;
    recompute();
  }

  // The panel's body: the box (one box under the header bar; its first row is the tools row, the hint at the left).
  function boxNode(list) {
    return el('div', { class: 'surf landing-card landing-needs-box' },
      el('div', { class: 'ppr-bar' }, el('span', { class: 'ppr-tx ppr-hint', title: HINT }, HINT)),
      list);
  }

  /** Draws the section into the panel's body (a paint function of paintSet().def). */
  function paint(body) {
    container = body;
    container.dataset.sig = '';
    repaint();
  }

  /** Starts listening: the store's snapshot, the questions store, the other list's choices. Returns nothing; stop() undoes it. */
  function start() {
    if (started) return;
    started = true;
    offs = [
      store.subscribe((next) => { snap = next ?? { needs: [], look: [], more: [] }; recompute({ arrive: true }); }),
      onPrefsChange(() => recompute()),
    ];
    const offQ = questions?.subscribe?.((q) => { questionRows = Array.isArray(q?.rows) ? q.rows : []; });
    if (typeof offQ === 'function') offs.push(offQ);
  }

  function stop() {
    started = false;
    for (const off of offs) { try { off(); } catch { /* already gone */ } }
    offs = [];
    dropCard();
    container = null;
  }

  return {
    paint, start, stop,
    summary: () => summaryText(view),
    view: () => drawn(),
    _openId: () => openId, _toggle: toggle, _held: () => held, _acted: (id) => { acted = id; },
    _fold: fold, _quiet: quiet, _onlyMe: onlyMe, _lane: lane, _kind: kind, _seen: seen,
  };
}
