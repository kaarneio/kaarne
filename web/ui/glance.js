// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/glance.js — the one-glance strip of the Configure pages: a row of tiles,
// each a KEY (small capitals), a VALUE with its "of N", ONE detail line, and room for a mark beside the key.
// A glance tile is not a card: it has no header bar.
//
// The tile is the plan page's live tile, reused as it is (style.css PLAN-PAGE-REDESIGN: .ppr-tile, .ppr-tk, .ppr-tvrow, .ppr-tv,
// .ppr-of, .ppr-td; tone .ppr-tile-warn / .ppr-tile-quiet). The strip is its own (.ui-gl, block CONFIGURE-KIT): the plan page's
// .ppr-glance carries that page's sticky-toolbar margin and folds by the window, this strip folds by its own width.
// card.js's statTile()/cardGrid() are not used: statTile draws a .card whose label is an h2 inside the box, with no "of N" and no
// one-line detail, and cardGrid is an auto-fit grid of 220 px cells — neither is this tile.
// Kit-only: imports dom.js and nothing from a view. A mark (workMarks.js marks()) is passed in by the page as nodes.
//
// A tile is a <div>; with onClick it is a <button>, with href an <a> (a real link). Every one-line part (value, of, detail) is cut
// with an ellipsis, its full text in the tooltip; the tile's title and, when it acts, its accessible name say all of it.

import { el } from '../dom.js';

const TONES = new Set(['warn', 'quiet']);
const isNode = (v) => v != null && typeof v === 'object' && typeof v.nodeType === 'number';
const textOf = (v) => (v == null ? '' : isNode(v) ? String(v.textContent ?? '') : String(v));
const oneLine = (children, full, cls) => el('span', { class: `ppr-tx ${cls}`, 'data-one': '', title: full || null }, children);

/**
 * One tile.
 * @param {{ key?: string, label: string, value: string|number|Node, of?: string|null, detail?: string|Node|null, full?: string|null,
 *           mark?: Node|Node[]|null, tone?: ''|'warn'|'quiet', onClick?: (e: Event) => void, href?: string|null }} t
 *   full: a longer text for the detail's tooltip (the detail line itself is cut to one line).
 */
export function glanceTile({ key = null, label, value, of = null, detail = null, full = null, mark = null, tone = '', onClick = null, href = null } = {}) {
  const valueText = textOf(value);
  const detailText = textOf(detail);
  const detailFull = full ? `${detailText} — ${full}` : detailText;
  const spoken = `${label}: ${valueText}${of ? ` ${of}` : ''}.${detailText ? ` ${detailFull}` : ''}`.replace(/\s+/g, ' ').trim();
  const cls = ['ppr-tile', 'ui-gl-tile', TONES.has(tone) ? `ppr-tile-${tone}` : null, key ? `ui-gl-${String(key).replace(/[^\w-]+/g, '-')}` : null]
    .filter(Boolean).join(' ');
  const kids = [
    el('span', { class: 'ppr-tk' }, label, [mark].flat(Infinity).filter(Boolean)),
    el('span', { class: 'ppr-tvrow' }, oneLine(value, valueText, 'ppr-tv'), of ? oneLine(of, of, 'ppr-of') : null),
    detail != null && detailText !== '' ? oneLine(detail, detailFull, 'ppr-td') : null,
  ];
  const common = { class: cls, 'data-tile': key, title: spoken };
  if (href) return el('a', { ...common, href, 'aria-label': spoken }, kids);
  if (onClick) return el('button', { ...common, type: 'button', 'aria-label': spoken, onclick: onClick }, kids);
  return el('div', common, kids);
}

/**
 * The strip: tiles in one row (five at the drawn width; three, then two, as its own width shrinks).
 * @param {Array<object|Node>} tiles  glanceTile() options, or nodes already built
 * @param {{ label?: string }} [o]    the group's accessible name
 */
export function glance(tiles = [], { label = 'At a glance' } = {}) {
  const nodes = tiles.map((t) => (isNode(t) ? t : glanceTile(t))).filter(Boolean);
  return el('div', { class: 'ui-gl' },
    el('div', { class: 'ui-gl-grid', role: 'group', 'aria-label': label, 'data-n': String(Math.min(nodes.length, 6)) }, nodes));
}
