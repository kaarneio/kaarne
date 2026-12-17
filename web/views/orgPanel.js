// SPDX-License-Identifier: AGPL-3.0-or-later
// The titled box of the Organisation pages (orgChart.js, orgChartEditor.js, orgChartFile.js,
// orgChartPicker.js) drawn as the kit's panel: the header bar ABOVE (chevron toggle + title, the chips as its summary, the box's own
// actions at its end) and the body in one card under it, which carries no title of its own. It takes the arguments of the kit's
// card({ title, chips, actions, body }) it replaces, and it is the shared headedPanel() (web/ui/page.js) with those arguments mapped —
// nothing of the panel is copied here. The header is the only collapse toggle (mouse, Enter, Space: panelHost's own <button>).
//
// The Organisation pages draw a box again on every poll and every edit (replace(slot, …)), so the fold is kept per browser under
// 'kaarne.org.sub.<key>.layout.v1': the box that is drawn again finds its state, as a page's own panels do.

import { el } from '../dom.js';
import { headedPanel } from '../ui/page.js';

const some = (list) => (list ?? []).filter((n) => n != null && n !== false);

/**
 * orgPanel({ key, title, chips?, actions?, body, state? }) -> the <section> (a panel header above, the body's card below).
 *  key      stable name of the box on its page (the storage key, data-org-panel).
 *  title    the header's title (text or node).
 *  chips    nodes shown in the header after the title.
 *  actions  nodes shown at the end of the header; using one never folds the panel.
 *  body     node(s) of the body: no title in it.
 *  state    'expanded' (default) | 'collapsed' — used when this browser has nothing stored for `key`.
 */
export function orgPanel({ key, title, chips = [], actions = [], body = null, state = 'expanded' } = {}) {
  const chipList = some(chips);
  const actionList = some(actions);
  const wrap = el('div', { class: 'ui-card-body org-panel-body' }, body);
  wrap.style.marginTop = '0'; // the old card put its body under its own head; here the header is outside the box
  const panel = headedPanel({
    title,
    summary: chipList.length ? el('span', { class: 'chip-row' }, ...chipList) : null,
    actions: actionList.length ? el('span', { class: 'actions' }, ...actionList) : null,
    body: wrap,
    expanded: state !== 'collapsed',
    storageKey: `kaarne.org.sub.${key}.layout.v1`,
    className: 'org-panel',
  });
  panel.element.setAttribute('data-org-panel', key);
  // headedPanel draws its body the first time the panel is expanded. A box that starts folded (its fold kept from an earlier draw) would
  // have no body in the page until then, and the pages look into their boxes after the draw (the editor's problem lines, the checks): so the
  // body is already in the folded panel, unseen, and the first expand puts it in its box.
  if (!panel.isExpanded()) panel.element.querySelector(':scope > .panel-body')?.append(wrap);
  return panel.element;
}
