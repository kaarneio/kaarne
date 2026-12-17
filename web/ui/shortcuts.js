// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/shortcuts.js — the app's few global keyboard shortcuts, and the '?'
// panel that lists them. Deliberately minimal: every
// shortcut here is a single printable key that does nothing while the user is
// typing, so none of them can eat a keystroke meant for a field.
//
//   /      focus the page's filter input ([data-shortcut-focus]); on a page with
//          none, the global search box in the content bar ([data-shortcut-search])
//   Esc    in one of those inputs: clear the text; on an empty one: leave the field
//          (every dialog, menu and panel already closes itself on Esc)
//   ?      open (or close) this list
//   ctrl/⌘-click on a link opens it in a tab (app.js, existing) — listed, not owned here
//
// A view opts its filter input in with the attribute data-shortcut-focus — a
// stable marker, not a class, so restyling a filter never breaks the shortcut.
// Kit-only: imports only dom.js and dialog.js, nothing from a view.

import { el } from '../dom.js';
import { modal } from './dialog.js';

export const SHORTCUTS = [
  { keys: '/', description: 'Focus the filter on this page, or the global search if the page has none.' },
  { keys: 'Esc', description: 'Clear the filter you are typing in; close a dialog, menu or panel.' },
  { keys: '?', description: 'Show this list of shortcuts.' },
  { keys: 'Ctrl/⌘ + click', description: 'Open a link in its own tab instead of replacing this page (existing).' },
];

const FILTER_SEL = '[data-shortcut-focus]';
const SEARCH_SEL = '[data-shortcut-search]';

// True when a keystroke would land in text the user is entering — the shortcuts
// stand down for all of these.
function isTyping(t) {
  if (!t || !t.tagName) return false;
  const tag = t.tagName.toUpperCase();
  if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return true;
  if (t.isContentEditable === true) return true;
  const ce = t.getAttribute?.('contenteditable');
  return ce != null && ce !== 'false';
}

// The first match that is actually on screen (a pinned-but-inactive tab keeps
// its view mounted but display:none, and offsetParent is null for those).
function firstVisible(sel) {
  return [...document.querySelectorAll(sel)].find((n) => n.offsetParent !== null) ?? null;
}

let closePanel = null;

export function shortcutsPanel() {
  return el('div', { class: 'ui-shortcuts' },
    el('dl', { class: 'ui-shortcuts-list' },
      SHORTCUTS.map((s) => [
        el('dt', {}, el('kbd', { class: 'ui-kbd' }, s.keys)),
        el('dd', {}, s.description),
      ])));
}

export function openShortcutsPanel() {
  if (closePanel) return closePanel;
  closePanel = modal('Keyboard shortcuts', shortcutsPanel(), { onClose: () => { closePanel = null; } });
  return closePanel;
}

export function onShortcutKeydown(ev) {
  if (ev.defaultPrevented) return;
  if (ev.ctrlKey || ev.metaKey || ev.altKey) return;
  const target = ev.target;

  if (ev.key === 'Escape') {
    const marked = target?.hasAttribute?.('data-shortcut-focus') || target?.hasAttribute?.('data-shortcut-search');
    if (!marked) return;
    ev.preventDefault();
    if (target.value) {
      target.value = '';
      target.dispatchEvent(new Event('input', { bubbles: true }));
    } else target.blur?.();
    return;
  }

  if (isTyping(target)) return;

  if (ev.key === '/') {
    const field = firstVisible(FILTER_SEL) ?? firstVisible(SEARCH_SEL);
    if (!field) return;
    ev.preventDefault();
    field.focus();
    field.select?.();
    return;
  }

  if (ev.key === '?') {
    // Another dialog is already open and it is not ours: do not stack on top of it.
    if (!closePanel && document.querySelector('.modal-overlay')) return;
    ev.preventDefault();
    if (closePanel) closePanel();
    else openShortcutsPanel();
  }
}

let installed = false;
export function isInstalled() { return installed; }
export function installShortcuts() {
  if (installed) return;
  installed = true;
  document.addEventListener('keydown', onShortcutKeydown);
}
