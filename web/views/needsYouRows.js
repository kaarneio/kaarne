// SPDX-License-Identifier: AGPL-3.0-or-later
// THE DOM OF THE NEEDS-YOU LIST: the filter bar, a section, a row, the line
// "nothing here" and the foot line. The rail's panel (needsYouTenant.js) draws with them; the Overview reuses them.
//
// They draw what viewOf() says (web/needsYouView.js) and nothing more: no store, no request, no prefs. An act (a filter,
// a fold, a quiet button, a row) is told to the caller through `on`, which keeps the choice and draws again.
//
// The drawing's kit classes are the live plan page's own (the class-map, web/style.css):
//   .k-grp -> .ppr-grp (a section is a <details>, a group line, never a card)   .k-row -> .ppr-row   .k-tx -> .ppr-tx
//   .k-seg -> .ppr-seg / .ppr-seg-btn   .k-btn -> .ppr-btn   .k-field -> .ppr-field   .k-tag -> .ppr-tag
//   the card a row opens into: .k-open.k-child -> .ppr-open.ppr-child (web/views/needsYouCard.js cardNode)
// The classes the drawing made for this list keep their names: .nx, .nx-fbar, .nx-lane, .nx-kinds, .nx-kbtn, .nx-sec, .nx-name,
// .nx-quiet, .nx-mark (.mk-q ... .mk-t), .nx-r (.nx-k-q ...), .nx-grp-h, .nx-none, .nx-more. Style: block RAIL-NEEDS-YOU-SECTIONS.

import { el } from '../dom.js';
import { titleParts } from './needsYouCard.js';
import { NOTIFY_ATTR } from '../ui/notifyTab.js'; // A row's link is a notification target

/** The drawing's one-letter kind of each section (its mark class mk-<letter>, its row class nx-k-<letter>). */
export const KIND_LETTER = Object.freeze({
  questions: 'q', sessions: 's', messages: 'm', drafts: 'd', look: 'w', 'agent-questions': 'a', updates: 'u', started: 't',
});

/** The words of the filter bar and the lines under the list. */
export const WORDS = Object.freeze({
  onlyMe: 'only what needs me',
  everything: 'everything',
  onlyMeTitle: 'Only what waits for you: questions you rule, sessions with no lead but you, messages to you, draft plans',
  everythingTitle: 'Everything the panel knows of, session updates and started tasks included',
  lane: 'lane',
  allLanes: 'all lanes and plans',
  kinds: 'kinds',
  quiet: 'quiet',
  quietOn: 'quiet ✓',
  quietTitle: 'Quiet: the kind stays listed and folded, is drawn muted, is not counted on the badge and never opens the panel by itself',
  none: 'Nothing here with these filters.',
  showEverything: 'show everything',
});

// The row's state edge, as the drawing colours it: amber where it waits for you (not a message: its edge is the kind's blue),
// blue for a task at work, red for a failure worth a look.
const ROW_STATE = Object.freeze({ questions: 's-blocked', sessions: 's-blocked', drafts: 's-blocked', started: 's-live' });

const letterOf = (key) => KIND_LETTER[key] ?? 'x';
const oneLine = (text) => String(text ?? '').replace(/\s+/g, ' ').trim();

// The glyph of a mark: the drawing's ("?" for a question, "!" for worth a look, an icon for the rest). The icons are the drawing's own,
// outlines on a 16 grid (its kit's symbols terminal, mail, plan and history; the play triangle is its one filled path): the shapes below are
// their contents, and the stroke (1.5, round caps and joins, no fill) comes from style.css (.nx-mark svg.nx-ic), as the kit's .k-ic.
const SVG_NS = 'http://www.w3.org/2000/svg';
const GLYPH_SHAPES = Object.freeze({
  terminal: [['rect', { x: '1.5', y: '2.5', width: '13', height: '11', rx: '1.5' }], ['path', { d: 'M4.5 6l2 2-2 2' }]],
  mail: [['rect', { x: '1.5', y: '3.5', width: '13', height: '9', rx: '1' }], ['path', { d: 'M2 4.5l6 4.5 6-4.5' }]],
  plan: [['rect', { x: '2.5', y: '2.5', width: '11', height: '11', rx: '1.5' }], ['path', { d: 'M5 6h6M5 8.5h6M5 11h3.5' }]],
  clock: [['path', { d: 'M2.500 8a5.500 5.500 0 1 0 1.700-4M2.500 2.500V5H5M8 5v3l2 1.500' }]], // the drawing's history icon
  play: [['path', { d: 'M5 3v10l8-5z' }]],
});

function glyphSvg(shapes, filled) {
  const svg = document.createElementNS(SVG_NS, 'svg');
  svg.setAttribute('viewBox', '0 0 16 16');
  svg.setAttribute('aria-hidden', 'true');
  svg.classList.add('icon');
  svg.classList.add(filled ? 'nx-ic-fill' : 'nx-ic');
  for (const [tag, attrs] of shapes) {
    const node = document.createElementNS(SVG_NS, tag);
    for (const [k, v] of Object.entries(attrs)) node.setAttribute(k, v);
    svg.append(node);
  }
  return svg;
}

function glyphNode(glyph) {
  switch (glyph) {
    case 'question': return '?';
    case 'alert': return '!';
    case 'terminal': case 'mail': case 'plan': case 'clock': return glyphSvg(GLYPH_SHAPES[glyph], false);
    case 'play': return glyphSvg(GLYPH_SHAPES.play, true);
    default: return '·';
  }
}

/** The kind's mark: one shape and one colour per section (attentionKinds.js SECTIONS[].mark), the shape by class. */
export function markNode(section) {
  return el('span', { class: `nx-mark mk-${letterOf(section?.key)}`, 'aria-hidden': 'true' }, glyphNode(section?.mark?.glyph));
}

/**
 * When a row's thing happened, as the drawing prints it: the clock time today, else the day and month. `title` is the moment in
 * full. Pure; `now` is the reader's clock (ms).
 */
export function whenText(at, now = Date.now()) {
  const t = Date.parse(at ?? '');
  if (Number.isNaN(t)) return { text: '', title: '' };
  const d = new Date(t);
  const today = new Date(now);
  const sameDay = d.getFullYear() === today.getFullYear() && d.getMonth() === today.getMonth() && d.getDate() === today.getDate();
  const pad = (n) => String(n).padStart(2, '0');
  const text = sameDay ? `${pad(d.getHours())}:${pad(d.getMinutes())}` : d.toLocaleDateString(undefined, { day: 'numeric', month: 'short' });
  return { text, title: d.toLocaleString() };
}

/** The id the card of an item carries (cardNode draws `ny-card-<id>`), for the row's aria-controls. */
export const cardDomId = (item) => `ny-card-${String(item?.id ?? 'x').replace(/[^\w-]+/g, '-')}`;

/**
 * A row: mark | what it is | what stands now | when. Under 560 px of list it is two lines (the style's container rule).
 * A row is a button in all but its tag (the drawing's row is a div): Enter and Space open it as a click does.
 * @param {object} item a NeedsYouItem (attentionKinds.js)
 * @param {{ section: object, open?: boolean, held?: boolean, now?: number, onOpen?: (id: string) => void, chip?: Node|null,
 *           link?: string|null }} o
 *   `chip`: a node drawn after the title in its cell (the Overview's workspace chip); the rail passes none.
 *   `link`: the hash of the row's target ('#/...'): drawn as a small "Open" link after the chip, marked data-notify so a plain
 *   click follows Settings -> Me "Open notifications in a new tab" (ui/notifyTab.js); the row itself still opens its card.
 */
export function rowNode(item, { section, open = false, held = false, now = Date.now(), onOpen = null, chip = null, link = null } = {}) {
  const letter = letterOf(section?.key ?? item?.section);
  const parts = titleParts(item);
  // The bold lead, then the rest muted (the drawing's "<b>Q:</b> <span class=rest>"); a title with no lead is one plain text.
  const lead = parts.some((p) => p.b);
  const what = parts.map((p, i) => [i ? ' ' : null, p.b ? el('b', {}, p.text.trim()) : (lead ? el('span', { class: 'rest' }, p.text.trim()) : p.text.trim())]);
  const when = whenText(item?.at, now);
  const tone = ROW_STATE[section?.key ?? item?.section] ?? (item?.tone === 'critical' ? 's-failed' : '');
  const row = el('div', {
    class: ['ppr-row', 'nx-r', `nx-k-${letter}`, tone, open ? 'is-open' : '', held ? 'is-held' : ''].filter(Boolean).join(' '),
    role: 'button', tabindex: '0', 'aria-expanded': open ? 'true' : 'false', 'aria-controls': open ? cardDomId(item) : null,
    'data-id': item?.id, 'data-lane': item?.lane?.key ?? null, 'data-focus': `row:${item?.id}`,
  },
    markNode(section ?? { key: item?.section }),
    el('span', { class: 'ppr-t' }, el('span', { class: 'ppr-tx', title: oneLine(item?.fullTitle ?? item?.title) || null }, what), chip, link ? goLink(item, link) : null),
    el('span', { class: 'ppr-c' }, el('span', { class: 'ppr-tx' }, oneLine(item?.now))),
    el('span', { class: 'ppr-c ppr-w', title: when.title || null }, when.text));
  if (onOpen) {
    // A click or a key on the row's own link follows the link (the capture listener of app.js / the browser): it never toggles the card.
    const onLink = (e) => Boolean(e.target?.closest?.(`a[${NOTIFY_ATTR}]`));
    row.addEventListener('click', (e) => { if (!onLink(e)) onOpen(item.id); });
    row.addEventListener('keydown', (e) => {
      if (e.key !== 'Enter' && e.key !== ' ') return;
      if (onLink(e)) return;
      e.preventDefault();
      onOpen(item.id);
    });
  }
  return row;
}

// The link back to the target of a row, as the Overview's rows had it before the rework (the row was a link then, data-notify).
function goLink(item, href) {
  const what = oneLine(item?.fullTitle ?? item?.title);
  return el('a', {
    class: 'nx-go', href, [NOTIFY_ATTR]: '1',
    title: 'Open it as a page (a new tab, or in place: Settings → Me, "Open notifications in a new tab")',
    'aria-label': what ? `Open: ${what}` : 'Open',
  }, 'Open');
}

/**
 * A section: a <details> group line with its mark, name, count, why and the "quiet" button, then its rows ("Session updates":
 * under its group headings). `cardFor(item)` returns the card node of the open row (drawn under it), or null.
 * @param {object} section one of viewOf().sections
 * @param {{ openId?: string|null, heldId?: string|null, now?: number, cardFor?: (item) => Node|null,
 *           on?: { open?: (id) => void, fold?: (key, open) => void, quiet?: (key) => void },
 *           chip?: (item) => Node|null, link?: (item) => string|null }} o  `chip`: the node a row draws after its title, or
 *           null; `link`: the hash of a row's target for its "Open" link, or null
 */
export function sectionNode(section, { openId = null, heldId = null, now = Date.now(), cardFor = () => null, on = {}, chip = null, link = null } = {}) {
  const letter = letterOf(section.key);
  const quietBtn = el('button', {
    type: 'button', class: 'nx-quiet', 'data-nx-quiet': section.key, 'aria-pressed': section.quiet ? 'true' : 'false',
    title: WORDS.quietTitle, 'data-focus': `quiet:${section.key}`,
  }, section.quiet ? WORDS.quietOn : WORDS.quiet);
  quietBtn.addEventListener('click', (e) => { e.preventDefault(); e.stopPropagation(); on.quiet?.(section.key); });

  const summary = el('summary', { 'data-focus': `sec:${section.key}` },
    markNode(section),
    el('span', { class: 'ppr-tx nx-name' }, section.label),
    el('span', { class: 'ppr-n', 'data-nx': 'count' }, section.countText),
    el('span', { class: 'ppr-tx ppr-why' }, section.why),
    el('span', { class: 'ppr-right' }, quietBtn));

  const drawRows = (rows) => rows.flatMap((item) => {
    const open = item.id === openId;
    const row = rowNode(item, { section, open, held: item.id === heldId, now, onOpen: on.open, chip: chip ? chip(item) : null, link: link ? link(item) : null });
    const card = open ? cardFor(item) : null;
    return card ? [row, card] : [row];
  });
  const body = section.groups?.length
    ? section.groups.map((g) => el('div', { class: 'nx-grp', 'data-group': g.key },
      el('div', { class: 'nx-grp-h' }, `${g.label} `, el('span', { class: 'n' }, String(g.count))),
      ...drawRows(g.rows)))
    : drawRows(section.rows);

  const det = el('details', {
    class: `ppr-grp nx-sec${section.quiet ? ' is-quiet' : ''}`, 'data-kind': section.key, 'data-letter': letter,
    'data-counted': section.counted ? 'true' : 'false',
  }, summary, ...body);
  det.open = !!section.open;
  // A fold made by the reader: told once, and only when it differs from what the view drew (setting `open` while drawing fires
  // a toggle event too, which must not be read as the reader's choice).
  det.addEventListener('toggle', () => { if (det.open !== !!section.open) on.fold?.(section.key, det.open); });
  return det;
}

/**
 * The filter bar: "only what needs me" | "everything" with their numbers, the lane select, and one button per kind (aria-pressed
 * = shown; a quiet kind's mark is drawn muted).
 * @param {object} view viewOf()'s result
 * @param {{ onlyMe?: (on) => void, lane?: (key) => void, kind?: (key) => void }} on
 */
export function filterBar(view, on = {}) {
  const seg = (onlyMe, label, n, title, dataN) => {
    const b = el('button', {
      type: 'button', class: 'ppr-seg-btn', 'aria-pressed': view.onlyMe === onlyMe ? 'true' : 'false', title,
      'data-set': `me:${onlyMe ? 1 : 0}`, 'data-focus': `me:${onlyMe ? 1 : 0}`,
    }, `${label} `, el('span', { class: 'n', 'data-nx': dataN }, String(n)));
    b.addEventListener('click', () => on.onlyMe?.(onlyMe));
    return b;
  };

  const select = el('select', { class: 'ppr-field', 'data-nx': 'lane', 'aria-label': 'Lane or plan', 'data-focus': 'lane' },
    el('option', { value: 'all' }, WORDS.allLanes),
    ...(view.lanes ?? []).map((l) => el('option', { value: l.key }, l.title)));
  select.value = view.lane ?? 'all';
  select.addEventListener('change', () => on.lane?.(select.value));

  const kinds = (view.kinds ?? []).map((k) => {
    const b = el('button', {
      type: 'button', class: `ppr-btn nx-kbtn${k.quiet ? ' is-quiet' : ''}`, 'data-nx-kind': k.key, 'data-name': k.label,
      'aria-pressed': k.hidden ? 'false' : 'true', 'data-focus': `kind:${k.key}`,
      title: `${k.label}${k.hidden ? ': hidden. Click to show it again.' : `: shown${k.quiet ? ', quiet' : ''}. Click to hide this kind.`}`,
    }, markNode(k), el('span', { class: 'lbl' }, k.short), el('span', { class: 'n' }, String(k.count)));
    b.addEventListener('click', () => on.kind?.(k.key));
    return b;
  });

  const meCount = view.badge;
  return el('div', { class: 'nx-fbar' },
    el('span', { class: 'ppr-seg', role: 'group', 'aria-label': 'What is listed' },
      seg(true, WORDS.onlyMe, meCount, WORDS.onlyMeTitle, 'n-me'),
      seg(false, WORDS.everything, view.everything, WORDS.everythingTitle, 'n-all')),
    el('label', { class: 'nx-lane' }, el('span', {}, WORDS.lane), select),
    el('div', { class: 'nx-kinds' }, el('span', { class: 'lead' }, WORDS.kinds), ...kinds));
}

/** The line drawn when the filters leave no section. */
export function noneLine() {
  return el('p', { class: 'nx-none' }, WORDS.none);
}

/**
 * The foot line: what "only what needs me" leaves out ("61 more need nothing from you: ..."), with "show everything". Null when the
 * view has no foot line.
 */
export function footLine(view, on = {}) {
  if (!view?.footLine) return null;
  const b = el('button', { class: 'ppr-btn', type: 'button', 'data-set': 'me:0', 'data-focus': 'more' }, WORDS.showEverything);
  b.addEventListener('click', () => on.onlyMe?.(false));
  return el('div', { class: 'nx-more' }, el('span', { 'data-nx': 'more' }, view.footLine), b);
}

/**
 * The whole list as drawn in the rail: the filter bar, the sections, the "nothing here" line, the foot line.
 * @param {object} view viewOf()'s result
 * @param {object} o sectionNode's options plus `list` (the data-nx-list value: 'r' in the rail, 'p' on a page)
 */
export function listNode(view, { list = 'r', ...o } = {}) {
  return el('div', { class: 'nx', 'data-nx-list': list },
    filterBar(view, o.on),
    ...view.sections.map((s) => sectionNode(s, o)),
    view.sections.length ? null : noneLine(),
    view.onlyMe ? footLine(view, o.on) : null);
}
