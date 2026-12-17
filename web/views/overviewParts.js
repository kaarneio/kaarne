// SPDX-License-Identifier: AGPL-3.0-or-later
// The pieces the Overview is built from: the box a section's body sits in (the tools row with
// its hint first), a one-line row of something that waits, a stale row that opens into its card, a table, a timeline, the note line and
// the "more" line. The page (overview.js) owns the data and the panels; this file only draws from what it is given.
//
// The classes are the live ones the plan page and the Configure pages already use (.surf.ppr-tasks, .ppr-bar, .ppr-row, .ppr-tl,
// .ppr-day, .ppr-facts, ui/rowCard.js, ui/glance.js); the few it adds start with ovm- (style.css, block OVERVIEW-PAGE).
// Everything that comes from an agent goes through el()/textContent: nothing here writes markup. No timer, no request.

import { el } from '../dom.js';
import { askAIBadge } from '../ui/chips.js';
import { rowCard } from '../ui/rowCard.js';
import { stalePrompt, snoozeItem, SNOOZE_DAYS } from '../ui/staleness.js';
import { NOTIFY_ATTR } from '../ui/notifyTab.js';

const MONTHS_SHORT = ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'];
const pad2 = (n) => String(n).padStart(2, '0');

// --- times, in the viewer's own clock (no "Z") ---------------------------------------------------------------------

/** "Aug 21". */
export function shortDate(ms) {
  const d = new Date(ms);
  return `${MONTHS_SHORT[d.getMonth()]} ${d.getDate()}`;
}

/** "19:54" for the viewer's today, else "Nov 10 00:58" (the one rule for a time on a row). */
export function whenText(ms, now = Date.now()) {
  if (!Number.isFinite(ms) || ms <= 0) return '';
  const d = new Date(ms);
  const n = new Date(now);
  const clock = `${pad2(d.getHours())}:${pad2(d.getMinutes())}`;
  return d.getFullYear() === n.getFullYear() && d.getMonth() === n.getMonth() && d.getDate() === n.getDate() ? clock : `${shortDate(ms)} ${clock}`;
}

/** "19:54": the clock of a time inside a day's fold. */
export function clockText(ms) {
  if (!Number.isFinite(ms) || ms <= 0) return '';
  const d = new Date(ms);
  return `${pad2(d.getHours())}:${pad2(d.getMinutes())}`;
}

/** The title cut into its bold name and the rest: "NAME: text" and "NAME — text" (the name at most 60 characters). */
export function splitTitle(title) {
  const t = String(title ?? '').replace(/\s+/g, ' ').trim();
  const m = /^(.{1,60}?)(:\s| — )/.exec(t);
  if (!m) return { name: t, rest: '' };
  return { name: m[1], rest: `${m[2] === ': ' ? ': ' : ' — '}${t.slice(m[0].length)}` };
}

// --- the box ----------------------------------------------------------------------------------------------------------------------

/**
 * A section's box: one L2 card whose first row is the tools row (the hint at the left, the extras at the right), then the content.
 * No title inside the box: the panel's header bar above it carries the title.
 */
export function box(hint, extras = [], ...children) {
  return el('div', { class: 'surf ppr-tasks landing-card ovm-box' },
    el('div', { class: 'ppr-bar' },
      el('span', { class: 'ppr-tx ppr-hint', title: hint }, hint),
      el('span', { class: 'ppr-sp' }),
      extras.filter(Boolean)),
    children);
}

/** The drawing's note line: a glyph and one sentence ("✓", "ⓘ"). */
export function noteLine(glyph, text) {
  return el('div', { class: 'ovm-note' }, el('span', { class: 'ovm-note-g', 'aria-hidden': 'true' }, glyph), el('span', {}, text));
}

/** The "more" line under a list: a button and what is shown (text and nodes). */
export function moreBar(button, ...what) {
  return el('div', { class: 'ppr-morebar ovm-more' }, button, el('span', { class: 'ppr-hint' }, what));
}

/** A small button of the tools row or a foot line. */
export function smallButton(label, onClick, attrs = {}) {
  return el('button', { class: 'ppr-btn', type: 'button', onclick: onClick, ...attrs }, label);
}

/** A small link of the tools row. */
export function smallLink(label, href, title = null) {
  return el('a', { class: 'ppr-btn', href, title }, label);
}

// --- a row of something that waits ------------------------------------------------------------------------------------------------

/**
 * One line: title | who or what | kind | when. The row is a link (a thread, a notification); `state` is its edge (blocked = waits for you).
 * @param {{ title: string, rest?: string, line?: string, cell?: Node|null (the kind chip), when?: string, href: string, state?: string, notify?: boolean,
 *           onClick?: ((e: Event) => void)|null, unread?: boolean, wsChip?: Node|null, kind?: string }} o
 */
export function needRow({ title, rest = '', line = '', cell = null, when = '', href, state = '', notify = false, onClick = null, unread = false, wsChip = null, kind = '' } = {}) {
  const full = `${title}${rest}`;
  const attrs = { class: `ppr-row ovm-need${state ? ` s-${state}` : ''}${unread ? ' landing-unread' : ''}`, href, 'data-kind': kind || null };
  if (notify) attrs[NOTIFY_ATTR] = '1';
  if (onClick) attrs.onclick = onClick;
  return el('a', attrs,
    el('span', { class: 'ppr-t' }, el('span', { class: 'ppr-tx', 'data-one': '', title: full }, el('b', {}, title), rest ? el('span', { class: 'ppr-rest-title' }, rest) : null), wsChip),
    el('span', { class: 'ppr-c' }, line ? el('span', { class: 'ppr-tx', 'data-one': '', title: line }, line) : null),
    el('span', { class: 'ppr-c ovm-x' }, cell),
    el('span', { class: 'ppr-c ppr-w' }, when));
}

/**
 * The drawing's chip (.k-chip = the live .ppr-chip): a pill, in a tone ('' neutral | good | work | warn | prov). `dot`: true = a dot in the chip's
 * tone; a tone name = a dot in that tone on a neutral chip (a draft plan: neutral chip, amber dot); false = no dot. Never colour alone: the text says it.
 */
export function kChip(text, { tone = '', dot = false, title = null, cls = '' } = {}) {
  const dotTone = dot === true ? tone : (typeof dot === 'string' ? dot : '');
  return el('span', { class: `ppr-chip${tone ? ` ${tone}` : ''}${cls ? ` ${cls}` : ''}`, title },
    dot ? el('span', { class: `ppr-dot${dotTone ? ` ${dotTone}` : ''}`, 'aria-hidden': 'true' }) : null,
    text);
}

/** The kind chip of a row. */
export function stateChip(text, opts = {}) {
  return kChip(text, opts);
}

// --- a stale row that opens into its card -----------------------------------------------------------------------------------------

/**
 * One stale item: age | title | kind · detail | last touched; the row opens into its card (the facts, Ask AI, Snooze).
 * @param {{ kind: string, id: string, title: string, workspace: string, ageDays: number, href: string }} item  staleItems() row
 * @param {{ detail?: string, touchedMs?: number, now?: number, storage: Storage, onAsk: Function, onSnoozed: () => void, wsChip?: Node|null }} o
 */
export function staleRow(item, { detail = '', touchedMs = NaN, now = Date.now(), storage, onAsk, onSnoozed, wsChip = null } = {}) {
  const { name, rest } = splitTitle(item.title);
  const touched = Number.isFinite(touchedMs) ? shortDate(touchedMs) : '';
  const line = [item.kind, detail].filter(Boolean).join(' · ');
  const facts = el('div', { class: 'ppr-facts' },
    fact('Kind', item.kind),
    fact('Last touched', Number.isFinite(touchedMs) ? `${shortDate(touchedMs)} · ${item.ageDays} days ago` : `${item.ageDays} days ago`),
    detail ? fact('State', detail) : null,
    item.workspace ? fact('Workspace', wsChip ?? item.workspace) : null);
  const r = rowCard({
    id: `stale-${item.kind}-${item.id}`, ord: `${item.ageDays}d`, title: name, rest: rest || null, line, when: touched, state: 'idle',
    card: {
      title: name, rest: rest || null,
      actions: [
        el('a', { class: 'ppr-btn', href: item.href }, 'Open'),
        askAIBadge((errorSlot) => onAsk({ workspace: item.workspace, kind: 'work', id: item.id, title: item.title }, errorSlot, { prompt: stalePrompt(item) })),
        el('button', {
          class: 'ppr-btn ovm-snooze', type: 'button', title: `Hide this for ${SNOOZE_DAYS} days (this browser only)`,
          onclick: () => { snoozeItem(storage, item, now); onSnoozed(); },
        }, `Snooze ${SNOOZE_DAYS}d`),
      ],
      body: () => [el('div', { class: 'ppr-fulltitle' }, el('span', { class: 'ppr-k' }, 'Title in full'), item.title), facts],
    },
  });
  r.element.classList.add('ovm-stale-item');
  r.element.dataset.stale = `${item.kind}:${item.id}`;
  return r;
}

function fact(label, value) {
  return el('div', {}, el('span', { class: 'ppr-k' }, label), el('div', { class: 'ppr-v' }, value));
}

// --- a table ----------------------------------------------------------------------------------------------------------------------

/**
 * @param {{ head?: Array<{ text: string, num?: boolean, opt?: boolean }>|null, rows: Array<{ cells: Array<{ node?: any, text?: any, cls?: string }>, href?: string|null, attrs?: object }> }} t
 */
export function table({ head = null, rows = [], label = null } = {}) {
  const t = el('table', { class: 'ovm-table', 'aria-label': label },
    head ? el('thead', {}, el('tr', {}, head.map((h) => el('th', { class: `${h.num ? 'num' : ''}${h.opt ? ' opt' : ''}`.trim() || null, scope: 'col' }, h.text)))) : null,
    el('tbody', {}, rows.map((r) => {
      const tr = el('tr', { class: r.href ? 'link' : null, ...(r.attrs ?? {}) }, r.cells.map((c) => el('td', { class: c.cls || null, title: c.title ?? null }, c.node ?? c.text ?? '')));
      if (r.href) tr.addEventListener('click', (e) => { if (!e.target?.closest?.('a, button')) globalThis.location.hash = r.href; });
      return tr;
    })));
  return el('div', { class: 'ovm-tblwrap' }, t);
}

// --- a timeline -------------------------------------------------------------------------------------------------------------------

const TONE_CLASS = { merge: ' ppr-ev-merge', rule: ' ppr-ev-rule', state: ' ppr-ev-state', ghost: ' ppr-ev-ghost' };
const KIND_CLASS = { merge: 'k-landing', rule: 'k-ruling' };

/** One entry of a timeline: the dot in its tone, then the first line (time | kind | headline | who). */
export function timelineEntry({ tone = '', when = '', kind = '', kindClass = '', head, href = null, who = '', fold = null, kindTitle = null, ws = null }) {
  const hl = href
    ? el('a', { class: 'ppr-hl ppr-tx', href, 'data-one': '', title: textOf(head) }, head)
    : el('span', { class: 'ppr-hl ppr-tx', 'data-one': '', title: textOf(head) }, head);
  return el('li', { class: `ppr-ev${TONE_CLASS[tone] ?? ''}` },
    el('div', { class: 'ppr-l1' },
      el('span', { class: 'ppr-when' }, when),
      el('span', { class: `ppr-kchip${kindClass || KIND_CLASS[tone] ? ` ${kindClass || KIND_CLASS[tone]}` : ''}`, title: kindTitle }, kind),
      hl,
      ws,
      who ? el('span', { class: 'ppr-who ppr-tx' }, who) : null),
    fold);
}

const textOf = (v) => (v != null && typeof v === 'object' && typeof v.nodeType === 'number' ? String(v.textContent ?? '') : String(v ?? ''));

/** The rest of a merged entry, folded under it: the second title peeks, the whole list opens. */
export function foldList(lines, { labelOpen = 'the rest' } = {}) {
  if (!lines.length) return null;
  return el('details', { class: 'ppr-fold ovm-fold' },
    el('summary', {}, el('span', { class: 'ppr-peek ppr-tx' }, lines[0].text), el('span', { class: 'ppr-lbl' }, labelOpen)),
    el('div', { class: 'ppr-fold-body' }, lines.map((l) => el('div', {}, l.when ? `${l.when}  ` : '', l.text))));
}

/** A day of a timeline: its summary line (name, date and what happened) and its entries. */
export function dayFold({ day, name, summary, open = false, entries = [] }) {
  const d = el('details', { class: 'ppr-day ovm-day', 'data-day': String(day) },
    el('summary', {}, el('b', {}, name), el('span', { class: 'ppr-tx ppr-daysum', title: summary }, summary)),
    entries.length ? el('ul', { class: 'ppr-tl' }, entries) : null);
  d.open = open;
  return d;
}
