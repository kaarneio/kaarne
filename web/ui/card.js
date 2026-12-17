// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/card.js — card(), cardGrid(). The hand-rolled card
// families (.card / .stat-tile / .group-card, plan-card, goal-item, memory's
// accordion row) each carried their own header/chips/actions markup. This is
// the one shape every specific card is built ON: the primitive they all share.
//
// Kit-only: imports only dom.js's el/icon, nothing from a view.

import { el, icon as iconNode } from '../dom.js';
import { STATE_WORDS } from './sessionStateWords.js'; // The one state -> word table

export { STATE_WORDS };

// variant picks the CSS modifier:
//  - 'node'   the default full card (plain .card)
//  - 'tile'   compact, grid-friendly (group-card's old role)
//  - 'row'    a single-line list row (plan-card's flat-list cousin)
//  - 'create' the "+ New" slide-in card (form.js's createCard() builds on
//             this variant directly)
//  - 'danger' the destructive-action card (workspaces.js's own .card-danger)
const VARIANT_CLASS = {
  node: '', tile: 'ui-card-tile', row: 'ui-card-row', create: 'ui-card-create', danger: 'card-danger',
};

// card({icon, title, chips, actions, body, foot, variant, href, onClick}) —
// href turns the card into a real <a> (keyboard/middle-click/copy-link all
// keep working, workPlans.js's own "the title stays a real anchor" rule);
// onClick makes it a clickable div that still lets a REAL inner <a>/<button>
// win over the card's own click (workPlans.js's planCard precedent: `if
// (!e.target.closest('a')) ...`, extended here to also exempt buttons since
// a card's own actions row is buttons, not anchors).
export function card({
  icon = null, title = null, chips = [], actions = [], body = null, foot = null, variant = 'node', href = null, onClick = null,
} = {}) {
  const cls = ['card', 'ui-card', VARIANT_CLASS[variant] ?? ''].filter(Boolean).join(' ');
  const hasHead = title != null || chips.length > 0 || actions.length > 0 || icon != null;
  const head = hasHead
    ? el('div', { class: 'ui-card-head' },
        el('div', { class: 'ui-card-title-row' },
          icon ? iconNode(icon) : null,
          title != null ? el('h2', {}, title) : null),
        chips.length ? el('div', { class: 'ui-card-chips chip-row' }, chips) : null,
        actions.length ? el('div', { class: 'ui-card-actions actions' }, actions) : null)
    : null;
  const contentNodes = [
    head,
    body != null ? el('div', { class: 'ui-card-body' }, body) : null,
    foot != null ? el('div', { class: 'ui-card-foot' }, foot) : null,
  ];

  if (href) return el('a', { class: `${cls} ui-card-link`, href }, ...contentNodes);
  if (onClick) {
    return el('div', {
      class: `${cls} ui-card-clickable`,
      onclick: (e) => { if (!e.target.closest('a, button')) onClick(e); },
    }, ...contentNodes);
  }
  return el('div', { class: cls }, ...contentNodes);
}

// cardGrid(cards) — the repeat(auto-fit, minmax(220px, 1fr)) shape
// .grid-tiles/.group-cards already use, generalized past just stat tiles
// and group-overview cards. A fixed CSS-only breakpoint rather than a
// per-call JS-computed one (unlike --sidebar-width/--orchbar-height, this
// has no drag/measured value driving it, so there is nothing to justify an
// inline custom-property write for).
export function cardGrid(cards) {
  return el('div', { class: 'ui-card-grid' }, cards);
}

// statTile(label, value, note, iconName) — the stat tile, on the kit's
// own 'tile' variant (dom.js's bare `.stat-tile` div was itself one of the
// divergent hand-rolled card families this kit exists to replace). Lives
// here rather than dom.js because dom.js is the foundation card() itself is
// built on (card.js imports el/icon FROM dom.js) — dom.js exporting a
// function that calls BACK into card() would be a circular import, not just
// an inconsistent layering. Every former dom.js caller now imports this
// instead (workPlans.js, overview.js, groupOverview.js, freshness.js,
// status.js) — one implementation, not a fork.
export function statTile(label, value, note, iconName) {
  return card({
    variant: 'tile',
    icon: iconName ?? null,
    title: label,
    body: [
      el('div', { class: 'stat-value' }, value),
      note ? el('div', { class: 'stat-note' }, note) : null,
    ],
  });
}

// stateCard({state, title, chips, line, meta, href, onClick, selected}) — the
// card the lanes and the pages share: a state edge on the left, a
// title line (state dot + title + optional right-aligned meta), a chip row and
// one mono, muted line (a last tool call, an id, a path).
//
// state: 'needs-you' | 'working' | 'idle' | 'sleeping' | 'stopped' | 'failed' | 'done' (anything else
// is treated as 'idle'). The edge comes from the --state-* tokens ('idle' uses
// the muted text colour); only needs-you and working carry a glow
// (--glow-needs-you / --glow-working). Flat: a hairline border, no shadow.
// State is never signalled by colour alone: the dot carries the
// state word as its title and aria-label, and the root has data-state.
//
// It does NOT build on card(): card()'s .card brings margin, padding and a
// shadow this one must not have, so the two share a file, not a class.
// chips: an array of nodes; line: a string (shown in full as its own title when
// the line is cut off) or a node; meta: a string or a node (an age, a count).
// href → a real <a>; onClick → a div that lets a real inner <a>/<button> win
// (card()'s rule); neither → a plain div. selected → aria-current + a class.
// The state words (STATE_WORDS) come from ui/sessionStateWords.js, the one table of the dashboard.

// foot: one small muted line under `line` (an age, counters),
// a string or a node; absent when not given — without it the DOM is exactly the
// one this function built before foot existed.
//
// patchStateCard(node, opts) — the same options, applied IN PLACE to a card
// stateCard() built (boardLanes.js's worker cards, re-drawn every poll): the
// root node is kept; its state classes, data-state, aria-current and href follow;
// the dot keeps its node and takes the new state word. Each part — the title
// line (title + meta), chips, line, foot — is rewritten only when what it shows
// changed (a signature per part: a string is its text; a node its tag, classes,
// title, aria-label, href and text). Chips are nodes the caller builds anew each
// time: pass `chipsSig` (a string) to keep unchanged chips; without it a
// non-empty chip row is rebuilt on every patch. The root's tag is fixed when it
// is built (an <a> for href, a <div> otherwise): a patch moves an <a>'s href and
// swaps the click handler, it does not turn one into the other.
const STATE_PARTS = ['top', 'chips', 'line', 'foot'];
const stateCards = new WeakMap(); // root -> { parts: {top, chips, line, foot}, sigs, dot, onClick, listening }

const present = (v) => v != null && v !== '';
function shownSig(v) {
  if (!present(v)) return '';
  if (Array.isArray(v)) return v.map(shownSig).join('\u0002');
  if (typeof v !== 'object') return `s\u0001${v}`;
  if (v.nodeType === 3) return `t\u0001${v.textContent}`;
  return ['n', v.tagName, v.className, v.getAttribute?.('title'), v.getAttribute?.('aria-label'), v.getAttribute?.('href'), v.textContent].join('\u0001');
}
let unsigned = 0; // a chip row with no chipsSig never matches its last one

function stateOf(state) { return Object.hasOwn(STATE_WORDS, state) ? state : 'idle'; }
function stateClass(st, selected, interactive) {
  return ['card--state', `card--state-${st}`, selected ? 'card--state-selected' : '',
    interactive ? 'card--state-interactive' : ''].filter(Boolean).join(' ');
}
function buildTop(dot, title, meta) {
  return el('div', { class: 'card--state-top' },
    dot,
    el('span', { class: 'card--state-title' }, title),
    present(meta) ? el('span', { class: 'card--state-meta muted' }, meta) : null);
}
function buildChips(chips) {
  const nodes = (chips ?? []).filter((c) => c != null);
  return nodes.length ? el('div', { class: 'card--state-chips' }, nodes) : null;
}
function buildLine(line) {
  return present(line) ? el('div', { class: 'card--state-line mono muted', title: typeof line === 'string' ? line : null }, line) : null;
}
function buildFoot(foot) {
  return present(foot) ? el('div', { class: 'card--state-foot muted small' }, foot) : null;
}
function chipsSigOf(chips, chipsSig) {
  if (!(chips ?? []).some((c) => c != null)) return '';
  return chipsSig != null ? `s\u0001${chipsSig}` : `u\u0001${++unsigned}`;
}

export function stateCard({
  state = 'idle', title = '', chips = [], chipsSig = null, line = null, meta = null, foot = null, href = null, onClick = null, selected = false,
} = {}) {
  const st = stateOf(state);
  const word = STATE_WORDS[st];
  const dot = el('span', { class: 'card--state-dot', role: 'img', title: word, 'aria-label': word });
  const parts = { top: buildTop(dot, title, meta), chips: buildChips(chips), line: buildLine(line), foot: buildFoot(foot) };
  const common = { class: stateClass(st, selected, href || onClick), 'data-state': st, 'aria-current': selected ? 'true' : null };
  const kids = STATE_PARTS.map((p) => parts[p]);
  const rec = {
    parts, dot, onClick, listening: !href && Boolean(onClick),
    sigs: { top: [shownSig(title), shownSig(meta)].join('\u0003'), chips: chipsSigOf(chips, chipsSig), line: shownSig(line), foot: shownSig(foot) },
  };
  let node;
  if (href) node = el('a', { ...common, href }, ...kids);
  else if (onClick) {
    node = el('div', {
      ...common,
      onclick: (e) => { if (!e.target.closest('a, button')) rec.onClick?.(e); },
    }, ...kids);
  } else node = el('div', common, ...kids);
  stateCards.set(node, rec);
  return node;
}

function listen(node, rec) {
  if (rec.listening) return;
  rec.listening = true;
  node.addEventListener('click', (e) => { if (!e.target.closest('a, button')) rec.onClick?.(e); });
}

export function patchStateCard(node, {
  state = 'idle', title = '', chips = [], chipsSig = null, line = null, meta = null, foot = null, href = null, onClick = null, selected = false,
} = {}) {
  const rec = stateCards.get(node);
  if (!rec) throw new TypeError('patchStateCard needs a card built by stateCard()');
  const st = stateOf(state);
  const word = STATE_WORDS[st];
  const isLink = node.tagName === 'A';
  if (isLink && href) node.setAttribute('href', href);
  rec.onClick = onClick;
  if (!isLink && onClick) listen(node, rec);
  node.className = stateClass(st, selected, isLink || Boolean(onClick));
  node.setAttribute('data-state', st);
  if (selected) node.setAttribute('aria-current', 'true');
  else node.removeAttribute('aria-current');
  if (rec.dot.getAttribute('title') !== word) {
    rec.dot.setAttribute('title', word);
    rec.dot.setAttribute('aria-label', word);
  }
  const next = {
    top: [[shownSig(title), shownSig(meta)].join('\u0003'), () => buildTop(rec.dot, title, meta)],
    chips: [chipsSigOf(chips, chipsSig), () => buildChips(chips)],
    line: [shownSig(line), () => buildLine(line)],
    foot: [shownSig(foot), () => buildFoot(foot)],
  };
  STATE_PARTS.forEach((name, i) => {
    const [sig, build] = next[name];
    if (rec.sigs[name] === sig) return;
    rec.sigs[name] = sig;
    const old = rec.parts[name];
    const fresh = build();
    rec.parts[name] = fresh;
    if (old && fresh) { node.insertBefore(fresh, old); old.remove(); } else if (old) old.remove();
    else if (fresh) {
      // in front of the first part after this one that is drawn, else last
      const after = STATE_PARTS.slice(i + 1).map((p) => rec.parts[p]).find(Boolean) ?? null;
      node.insertBefore(fresh, after);
    }
  });
}
