// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/rowCard.js — the shared kit of the Configure pages: a GROUP of rows, a
// ONE-LINE ROW, and the CHILD CARD a row opens into in place. Drawn after SITE-configure-hub.html (section Workspaces) and the child-card
// template (a child card's first row is its own header band, the chevron button left of the title, the actions at the right;
// the rest is the body; collapsed, the band alone stays; no title inside a box).
//
// Before this file the plan page (workTaskRows.js), the Organisation page (orgChart.js) and the Needs-you list (needsYouCard.js)
// each wrote this behaviour around the same CSS. The classes are the plan page's live ones, reused as they are:
//   group       details.ppr-grp > summary (.ppr-dot, title, .ppr-n count, .ppr-why, .ppr-right)
//   row         .ui-rc-row (its own grid: style.css block CONFIGURE-KIT) holding .ppr-ord | .ppr-t | .ppr-c | .ppr-c x | .ppr-c w
//   child card  .ppr-open.ppr-child > .ppr-chead [.ppr-chev, .ppr-ctitle, .ppr-cact] + .ppr-cbody; tabs .ppr-tabs / .ppr-tab / .ppr-pane
// Kit-only: imports dom.js and nothing from a view.
//
// BEHAVIOUR
//   - A row is one line, no button of its own: the row itself is the control (role=button, in the tab order). A click, Enter or
//     Space opens it; again closes it. aria-expanded follows, aria-controls names the card.
//   - The card is built on the FIRST open (its body and its first tab), inserted right after the row, and kept: a close hides it.
//   - The band's chevron (.ppr-chev, a real button: mouse, Enter, Space) folds the body and leaves the band; aria-expanded and the
//     label ("Collapse <title>" / "Expand <title>") follow, so does data-state. Opening the row again shows the card unfolded.
//   - Tabs: buttons with aria-pressed (the plan page's and the Organisation page's form); a pane is built the first time its tab
//     shows, so a page can make one read per tab when it first opens. onTab(key) is told every switch.

import { el } from '../dom.js';

const STATES = new Set(['live', 'idle', 'done', 'gated', 'blocked', 'failed']);
const isNode = (v) => v != null && typeof v === 'object' && typeof v.nodeType === 'number';
const textOf = (v) => (v == null ? '' : isNode(v) ? String(v.textContent ?? '') : String(v));
const safeId = (id) => String(id ?? 'x').replace(/[^\w-]+/g, '-');

function setHidden(node, on) {
  node.hidden = on;
  if (on) node.setAttribute('hidden', ''); else node.removeAttribute('hidden');
}

// One one-line slot: cut with an ellipsis, never wraps; its full text is the tooltip (the plan page's .ppr-tx rule).
function oneLine(children, full, cls = '') {
  return el('span', { class: `ppr-tx ${cls}`.trim(), 'data-one': '', title: full || null }, children);
}

// "<b>name</b> rest": the bold name and a muted rest, as one slot.
function titleSlot(title, rest, restClass) {
  const full = [textOf(title), textOf(rest)].filter(Boolean).join(' ');
  return oneLine([el('b', {}, title), rest ? [' ', el('span', { class: restClass }, rest)] : null], full);
}

/**
 * A group of rows: a details element with a name, a count and a "why" line.
 * @param {{ key?: string, title: string, count?: number|string|null, why?: string|null, right?: string|Node|null,
 *           dot?: ''|'good'|'work'|'warn'|'prov'|null, open?: boolean, rows?: Array<Node|{element: Node}> }} o
 * @returns {HTMLDetailsElement}
 */
export function rowGroup({ key = null, title, count = null, why = null, right = null, dot = null, open = true, rows = [] } = {}) {
  const d = el('details', { class: 'ppr-grp ui-rc-grp', 'data-rc-group': key },
    el('summary', {},
      dot != null ? el('span', { class: `ppr-dot${dot ? ` ${dot}` : ''}`, 'aria-hidden': 'true' }) : null,
      el('span', { class: 'ui-rc-gname' }, title),
      count != null ? el('span', { class: 'ppr-n' }, String(count)) : null,
      why ? oneLine(why, why, 'ppr-why') : null,
      right != null ? oneLine(right, textOf(right), 'ppr-right') : null),
    rows.map((r) => (isNode(r) ? r : r?.element)).filter(Boolean));
  d.open = open !== false;
  if (d.open) d.setAttribute('open', '');
  return d;
}

/**
 * A one-line row and the child card it opens into.
 * @param {object} o
 * @param {string} o.id                 unique on the page; the card's id is `ui-rc-<id>`
 * @param {string} [o.ord]              the short mark at the left (an initial, an ordinal)
 * @param {string|Node} o.title         the name, bold
 * @param {string|Node} [o.rest]        the rest of the title, muted
 * @param {string|Node} [o.line]        the middle cell: one line of what is inside
 * @param {Node} [o.chip]               the state cell (a chip); dropped first when the list is narrow
 * @param {string} [o.when]             the right cell (a time, a word), mono
 * @param {string} [o.state]            live | idle | done | gated | blocked | failed: the coloured left edge
 * @param {boolean} [o.open]            open at first (the card is then built at once)
 * @param {(open: boolean) => void} [o.onToggle]
 * @param {object} o.card               the child card:
 *        { title?, rest?, chips?: Node[], actions?: Node[], body?: () => Node|Node[], tabs?: [{ key, label, count?, build(pane) }],
 *          tab?: string, onTab?: (key) => void }
 *        title / rest default to the row's. body() runs once, at the first open, before the tabs.
 */
export function rowCard({
  id, ord = null, title, rest = null, line = null, chip = null, when = null, state = null, open = false, onToggle = null, card = {},
} = {}) {
  const domId = `ui-rc-${safeId(id)}`;
  const cardTitle = card.title ?? title;
  const cardRest = card.rest === undefined ? rest : card.rest;
  const label = [textOf(cardTitle), textOf(cardRest)].filter(Boolean).join(' ');

  const row = el('div', {
    class: `ui-rc-row${STATES.has(state) ? ` s-${state}` : ''}`, role: 'button', tabindex: '0', 'data-rc': id,
    'aria-expanded': 'false', 'aria-controls': domId,
  },
  el('span', { class: 'ppr-ord', 'aria-hidden': ord ? null : 'true' }, ord ?? ''),
  el('span', { class: 'ppr-t' }, titleSlot(title, rest, 'ppr-rest-title')),
  el('span', { class: 'ppr-c' }, line != null ? oneLine(line, textOf(line)) : null),
  el('span', { class: 'ppr-c ui-rc-x' }, chip),
  el('span', { class: 'ppr-c ui-rc-w' }, when ?? ''));

  const element = el('div', { class: 'ui-rc-item', 'data-rc-item': id }, row);
  let cardNode = null;
  let chev = null;
  let cbody = null;
  let showTab = () => {};
  let firstTab = null; // set by tabsOf(): shows the first tab once the card is in the page

  function foldBody(expanded) {
    chev.setAttribute('aria-expanded', expanded ? 'true' : 'false');
    chev.setAttribute('aria-label', `${expanded ? 'Collapse' : 'Expand'} ${label}`);
    setHidden(cbody, !expanded);
    cardNode.setAttribute('data-state', expanded ? 'expanded' : 'collapsed');
  }

  function build() {
    const bodyId = `${domId}-body`;
    chev = el('button', {
      class: 'ppr-chev', type: 'button', 'aria-expanded': 'true', 'aria-controls': bodyId,
      'aria-label': `Collapse ${label}`, title: 'Collapse or expand this card',
    }, el('span', { 'aria-hidden': 'true' }, '▸'));
    chev.addEventListener('click', () => foldBody(chev.getAttribute('aria-expanded') !== 'true'));
    const lead = typeof card.body === 'function' ? card.body() : card.body;
    cbody = el('div', { class: 'ppr-cbody', id: bodyId }, lead ?? null, tabsOf());
    const acts = [...(card.chips ?? []), ...(card.actions ?? [])].filter(Boolean);
    cardNode = el('div', { class: 'ppr-open ppr-child ui-rc-card', id: domId, 'data-state': 'expanded', 'data-rc-card': id },
      el('div', { class: 'ppr-chead' },
        chev,
        el('div', { class: 'ppr-ctitle' }, titleSlot(cardTitle, cardRest, 'rest')),
        acts.length ? el('div', { class: 'ppr-cact' }, acts) : null),
      cbody);
    element.appendChild(cardNode); // right after the row: the item holds the row, then its card
  }

  function tabsOf() {
    const tabs = (card.tabs ?? []).filter((t) => t && t.key);
    if (!tabs.length) return null;
    const panes = new Map();
    const built = new Set();
    const buttons = tabs.map((t) => el('button', {
      class: 'ppr-tab', type: 'button', 'data-tab': t.key, 'aria-pressed': 'false', 'aria-controls': `${domId}-pane-${safeId(t.key)}`,
    }, t.label, t.count != null ? el('span', { class: 'ppr-n' }, String(t.count)) : null));
    for (const t of tabs) {
      const pane = el('div', { class: 'ppr-pane', id: `${domId}-pane-${safeId(t.key)}`, 'data-pane': t.key });
      setHidden(pane, true);
      panes.set(t.key, pane);
    }
    showTab = (key, { tell = false } = {}) => {
      const t = tabs.find((x) => x.key === key) ?? tabs[0];
      for (const b of buttons) b.setAttribute('aria-pressed', b.getAttribute('data-tab') === t.key ? 'true' : 'false');
      for (const [k, pane] of panes) setHidden(pane, k !== t.key);
      if (!built.has(t.key)) {
        built.add(t.key);
        const pane = panes.get(t.key);
        const out = typeof t.build === 'function' ? t.build(pane) : null;
        if (out != null && out !== pane) pane.append(...[out].flat(Infinity).filter((n) => n != null && n !== false));
      }
      if (tell) card.onTab?.(t.key);
      return t.key;
    };
    buttons.forEach((b) => b.addEventListener('click', () => showTab(b.getAttribute('data-tab'), { tell: true })));
    const strip = el('div', { class: 'ppr-tabs', role: 'group', 'aria-label': `${label}: views` }, buttons);
    const holder = el('div', { class: 'ui-rc-tabbed' }, strip, [...panes.values()]);
    firstTab = () => showTab(card.tab ?? tabs[0].key);
    return holder;
  }

  const isOpen = () => row.getAttribute('aria-expanded') === 'true';
  function setOpen(next, { tell = true } = {}) {
    if (next === isOpen()) return;
    row.setAttribute('aria-expanded', next ? 'true' : 'false');
    row.classList.toggle('is-open', next);
    if (next) {
      if (!cardNode) {
        build();
        firstTab?.();
      } else {
        setHidden(cardNode, false);
        foldBody(true);
      }
    } else if (cardNode) {
      setHidden(cardNode, true);
    }
    if (tell) onToggle?.(next);
  }

  row.addEventListener('click', (e) => {
    const hit = e.target?.closest?.('a, button, input, select, textarea');
    if (hit && hit !== row && row.contains?.(hit)) return; // a real control inside the row keeps its own click
    setOpen(!isOpen());
  });
  row.addEventListener('keydown', (e) => {
    if (e.target !== row) return; // a key on a control inside the row is that control's
    if (e.key === 'Enter' || e.key === ' ' || e.key === 'Spacebar') {
      e.preventDefault?.();
      setOpen(!isOpen());
    }
  });

  if (open) setOpen(true, { tell: false });

  return {
    element,
    row,
    isOpen,
    open: () => setOpen(true),
    close: () => setOpen(false),
    toggle: () => setOpen(!isOpen()),
    showTab: (key) => (cardNode ? showTab(key, { tell: true }) : null),
    card: () => cardNode,
  };
}
