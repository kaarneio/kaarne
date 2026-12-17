// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/states.js — loading(), emptyState(), errorNotice(). The three
// non-happy-path renders almost every view already hand-writes inline
// (app.js's own route() loading-card placeholder; a bare `el('p', {class:
// muted}, '...')` for empty; the `e instanceof ApiError ? ... :
// friendlyMessage(e)` ternary repeated at nearly every catch block).
//
// errorNotice() reads api.js's ApiError/friendlyMessage — api.js is a leaf
// utility (like dom.js), not a view, so this stays inside the kit's "zero view
// imports" rule.

import { el, icon as iconNode, notice } from '../dom.js';
import { ApiError, friendlyMessage } from '../api.js';

// loading(text) — the fixed-height "Loading…" placeholder app.js's route()
// already shows during the 150ms-plus wait; one shared shape so a view that
// wants its OWN inline loading state (rather than waiting on the router's)
// matches it exactly.
export function loading(text = 'Loading…') {
  return el('div', { class: 'card loading-card' }, el('p', { class: 'muted' }, text));
}

// emptyState({icon, text, action}) — "nothing here yet," with an optional
// single way forward (e.g. a "+ New" button) — never just a bare muted
// paragraph with no next step, which is what most empty lists render today.
export function emptyState({ icon = null, text = 'Nothing here yet.', action = null } = {}) {
  return el('div', { class: 'ui-empty-state' },
    icon ? el('div', { class: 'ui-empty-icon' }, iconNode(icon, 28)) : null,
    el('p', { class: 'muted' }, text),
    action ? el('div', { class: 'ui-empty-action' }, action) : null);
}

// errorNotice(err) — the e instanceof ApiError ? `${status}: ${message}` :
// friendlyMessage(e) ternary app.js's route() and nearly every view's catch
// block already repeat by hand, as one component.
export function errorNotice(err) {
  return notice('critical', err instanceof ApiError ? `${err.status}: ${err.message}` : friendlyMessage(err));
}
