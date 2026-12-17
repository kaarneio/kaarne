// SPDX-License-Identifier: AGPL-3.0-or-later
// One titled section INSIDE a Settings panel, drawn as the kit's panel:
// a header bar above (chevron toggle + title, a summary line, the section's own actions) and the body under it.
// The titled card box of the old pages (a .card holding an h2, a hint and Save) becomes this; the card that remains
// is the body's content and carries no title. The header is the only collapse toggle (mouse, Enter, Space — the
// kit's own <button>), so there is no second chevron any more (the old foldable() of gateBuild.js).
//
// It reuses the shared helpers — panelHost() (web/ui/panels.js) in flow mode over a one-panel
// createPanelLayout() (web/ui/panelLayout.js) — and copies nothing from them. The style sheet's v2 rules
// (.cards-v2 .panel…) apply because the Settings page is panelPage({ v2: true }).
//
// The fold is remembered per browser under 'kaarne.settings.sub.<key>.layout.v1' (a redraw of the section
// finds it again), exactly the way a page's own panels are.

import { el } from '../../dom.js';
import { createPanelLayout } from '../../ui/panelLayout.js';
import { panelHost } from '../../ui/panels.js';

/**
 * subPanel({ key, title, summary?, actions?, body, state? }) -> { element, setSummary, layout }
 *
 *  key      stable id of this section on the Settings page (storage key, data-panel-id).
 *  title    the header's title text.
 *  summary  the hint line the old card put beside its title (string or node); shown in the header.
 *  actions  a node placed in the header (Save, a refresh button); using it never collapses the panel.
 *  body     the content node(s): the card of rows, with no title of its own.
 *  state    'expanded' (default) | 'collapsed' — used when this browser has nothing stored for `key`.
 */
export function subPanel({ key, title, summary = null, actions = null, body, state = 'expanded' }) {
  const layout = createPanelLayout({
    storageKey: `kaarne.settings.sub.${key}.layout.v1`,
    panels: [{ id: key, defaultState: state }],
  });
  const host = panelHost(layout, [{
    id: key, title, noHide: true, keepMounted: true, actions,
    mount(panelBody) { panelBody.append(...(Array.isArray(body) ? body : [body]).filter((n) => n != null)); },
  }], { flow: true });
  if (summary != null && summary !== '') host.setSummary(key, summary);
  host.element.querySelector('.panel-host-empty')?.remove(); // a noHide panel is never all-hidden: the kit's "Everything is hidden" line has no use here
  host.element.classList.add('st-subpanel');
  host.element.dataset.subpanel = key;
  return { element: host.element, setSummary: (content) => host.setSummary(key, content), layout };
}

/** sectionCard(...children) — the body's one card: the rows, no title of its own (the header above carries it). */
export function sectionCard(cls, ...children) {
  return el('div', { class: `card st-card${cls ? ` ${cls}` : ''}` }, ...children);
}

/**
 * formSection({ key, title, summary?, save, formClass, children, state? }) — a Settings form: the <form> wraps the whole
 * section, so the Save button in the header bar still submits it; the body is one titleless card of `children`.
 * `formClass` keeps the old card's own class (session-caps, build-settings …) on the form; `novalidate: false` for a form
 * that lets the browser pre-check its min/max (harnesses, indexing).
 */
export function formSection({ key, title, summary = null, save, formClass = '', children, state = 'expanded', novalidate = true }) {
  const section = subPanel({ key, title, summary, actions: save, body: sectionCard('', ...children), state });
  const form = el('form', { class: `st-form${formClass ? ` ${formClass}` : ''}`, novalidate: novalidate ? true : null }, section.element);
  return { form, section };
}

/**
 * titledSection({ key, title, summary?, chips?, actions?, body, state? }) — the replacement for a kit
 * `card({ title, chips, actions, body })` inside a Settings panel: the title, the chips and the actions go to the header bar
 * above (one actions slot, chips first), `body` goes in one titleless card below. Returns the section element.
 */
export function titledSection({ key, title, summary = null, chips = [], actions = [], body, state = 'expanded' }) {
  const head = [...chips, ...actions].filter((n) => n != null);
  return subPanel({
    key, title, summary, state,
    actions: head.length ? el('span', { class: 'chip-row st-subpanel-actions' }, ...head) : null,
    body: sectionCard('', ...(Array.isArray(body) ? body : [body])),
  }).element;
}
