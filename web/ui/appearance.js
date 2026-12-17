// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/appearance.js — the per-browser appearance options, as ONE LIST.
// A browser with nothing stored gets every
// option's default; the choice is a preference, not a secret (the same tier as
// the theme and the sidebar width: localStorage, through web/ui/prefs.js).
//
// This file writes the list, its storage and its attribute on <html>, and
// builds the drop-down behind the top bar's Theme button, openAppearanceMenu(),
// which only walks APPEARANCE_OPTIONS: no option id appears in its code. Adding
// an option later is one entry here plus its CSS (the CSS reads the attribute,
// e.g. html[data-menu-style="cards"]).
//
//   getAppearance(id)            the stored value, or the default when nothing
//                                is stored or the stored text is not a value
//                                (an option with `unsetValue`, Theme's 'system',
//                                is stored as NO key and NO attribute)
//   setAppearance(id, value)     stores it, sets the attribute, tells the
//                                subscribers (only when the value changed)
//   applyAppearance()            sets every option's attribute — also when
//                                nothing is stored (the default's attribute)
//   onAppearanceChange(fn)       fn(id, value) after a change; returns the
//                                unsubscribe function
//
// The storage and the root element can be passed in ({ storage, root }) so a
// test does not need a browser; by default they are localStorage (through
// pref()) and document.documentElement. So can the option list ({ options }):
// the menu is tested with a made-up extra entry.

import { pref, readKey, writeKey, removeKey } from './prefs.js';
import { el } from '../dom.js';

// The order of the list is the order of the rows in the menu: Theme, Rail
// background, Cards, Spacing, Headers. `unsetValue` names the value that is "nothing
// stored" (today's Theme button: no key, no attribute, the page follows the
// system); `bareOnly` marks an option that acts only while the rail background
// is hidden (the menu says so beside it while it is shown). No label, title or
// note speaks in pixels: Compact / Wide.
export const APPEARANCE_OPTIONS = [
  {
    // 'kaarne.theme' is the key of the button this replaces: a 'light' or 'dark'
    // stored by it keeps working, nothing is migrated.
    id: 'theme', label: 'Theme', storageKey: 'kaarne.theme', attr: 'data-theme',
    values: [{ value: 'system', label: 'System' }, { value: 'light', label: 'Light' }, { value: 'dark', label: 'Dark' }],
    defaultValue: 'system', unsetValue: 'system',
  },
  {
    id: 'railBg', label: 'Rail background', storageKey: 'kaarne.chrome.railBg', attr: 'data-rail-bg',
    values: [{ value: 'hidden', label: 'Hidden' }, { value: 'shown', label: 'Shown' }],
    defaultValue: 'hidden', // The bare look is the default
  },
  {
    // Drawn only with the background hidden, and only on the cards of the chrome:
    // style.css's APPEARANCE-MENU block sets --chrome-card-shadow from this attribute.
    id: 'cards', label: 'Cards', storageKey: 'kaarne.chrome.cards', attr: 'data-cards',
    values: [{ value: 'flat', label: 'Flat' }, { value: 'shadow', label: 'Shadow' }],
    defaultValue: 'flat', bareOnly: true,
  },
  {
    // The gap between the columns (the menu, the page, the right rail, the bottom
    // bar) is one CSS custom property, --chrome-gap, defined in style.css's
    // SIDE-MENU block from this attribute. Said in words, never in pixels.
    id: 'spacing', label: 'Spacing', storageKey: 'kaarne.chrome.spacing', attr: 'data-spacing',
    values: [{ value: 'compact', label: 'Compact' }, { value: 'wide', label: 'Wide' }],
    defaultValue: 'wide', bareOnly: true,
  },
  {
    // The headers of the CONTENT
    // area — the L1 panel headers inside a page that opted into the card system
    // (panelPage({ v2: true }), classes cards-v2 cards-v3). Always = every header is
    // the faint strip (background + radius, no rule), expanded or collapsed; Hidden = a
    // hairline under the header while expanded, the faint strip only while a panel is
    // collapsed. Read only by style.css's V2-BASE block, under
    // .cards-v3: the side rails, the menu bars and the bottom bar never read it.
    // A content option, so its key is not kaarne.chrome.*.
    id: 'headers', label: 'Headers', storageKey: 'kaarne.content.headers', attr: 'data-headers',
    values: [{ value: 'always', label: 'Always' }, { value: 'hidden', label: 'Hidden' }],
    defaultValue: 'always',
  },
];

const listeners = new Set();

function optionOf(id, options = APPEARANCE_OPTIONS) {
  return options.find((o) => o.id === id) ?? null;
}

// pref() reads the global localStorage; a test passes a storage of its own and
// gets the same get/set pair over it.
function storeOf(option, storage) {
  if (!storage) return pref(option.storageKey);
  return {
    get() { const raw = readKey(option.storageKey, { storage }); return raw == null ? null : raw; },
    set(value) {
      try {
        if (value == null) removeKey(option.storageKey, { storage });
        else writeKey(option.storageKey, String(value), { storage });
      } catch { /* storage full/disabled: the choice just doesn't persist */ }
    },
  };
}

function rootOf(root) {
  return root ?? (typeof document !== 'undefined' ? document.documentElement : null);
}

function isValue(option, value) {
  return option.values.some((v) => v.value === value);
}

export function getAppearance(id, { storage, options } = {}) {
  const option = optionOf(id, options);
  if (!option) return null;
  let stored = null;
  try { stored = storeOf(option, storage).get(); } catch { /* unreadable storage: the default */ }
  return isValue(option, stored) ? stored : option.defaultValue;
}

function writeAttribute(option, value, root) {
  const node = rootOf(root);
  if (value === option.unsetValue) node?.removeAttribute?.(option.attr);
  else if (node?.setAttribute) node.setAttribute(option.attr, value);
}

export function setAppearance(id, value, { storage, root, options } = {}) {
  const option = optionOf(id, options);
  if (!option || !isValue(option, value)) return false;
  const before = getAppearance(id, { storage, options });
  storeOf(option, storage).set(value === option.unsetValue ? null : value);
  writeAttribute(option, value, root);
  if (before !== value) {
    for (const fn of [...listeners]) {
      try { fn(id, value); } catch { /* a subscriber's bug must not wedge the others */ }
    }
  }
  return true;
}

export function applyAppearance({ storage, root, options = APPEARANCE_OPTIONS } = {}) {
  for (const option of options) writeAttribute(option, getAppearance(option.id, { storage, options }), root);
}

export function onAppearanceChange(fn) {
  listeners.add(fn);
  return function unsubscribe() { listeners.delete(fn); };
}

// --- the Appearance menu (the drop-down behind the top bar's Theme button) ----
//
// A small card in document.body, fixed under the button and right-aligned to it,
// role="dialog" (not modal). One row per option: its label, then its values as a
// segmented group (role="radiogroup" labelled by the row's label; each value a
// button with role="radio"). A choice applies at once through setAppearance and
// the menu STAYS OPEN; there is no Apply button and no native control or dialog.
//
// The button is found again through APPEARANCE_BUTTON_ATTR, because a change of
// the Menu option repaints the shell and with it the top bar: the menu is not
// part of the shell, so it stays open, keeps the focus and re-points at the new
// button (aria-expanded included).
//
// Keys: opening focuses the checked radio of the first row; each row is ONE tab
// stop (roving tabindex); arrows choose the next / previous value (wrapping),
// Home / End the first / last, Space and Enter choose the focused one; Escape
// closes and returns the focus to the button; a click outside, the focus leaving
// the menu and a navigation close it (focus not moved). Both document listeners
// (click in the capture phase, keydown) are removed on close.

export const APPEARANCE_BUTTON_ATTR = 'data-appearance-button';
export const APPEARANCE_NOTE = 'with the background hidden';

const MENU_WIDTH_PX = 264;
const EDGE_PX = 8;
const GAP_PX = 6;

let current = null; // { close } of the one open menu

export function isAppearanceMenuOpen() {
  return current !== null;
}

export function closeAppearanceMenu() {
  current?.close();
}

// openAppearanceMenu(button, { options, storage, root }) -> close
export function openAppearanceMenu(button, { options = APPEARANCE_OPTIONS, storage, root } = {}) {
  closeAppearanceMenu(); // one at a time
  const opts = { storage, root, options };
  const read = (option) => getAppearance(option.id, opts);

  // The live button: the one passed in, or — after a repaint of the top bar — the
  // one now carrying the data attribute.
  function anchor() {
    if (button.isConnected !== false) return button;
    return document.querySelector?.(`[${APPEARANCE_BUTTON_ATTR}]`) ?? button;
  }

  const rows = options.map((option) => {
    const labelId = `appearance-label-${option.id}`;
    const radios = option.values.map((v) => el('button', {
      class: 'appearance-menu-radio', type: 'button', role: 'radio',
      'aria-checked': 'false', tabindex: '-1', 'data-value': v.value,
    }, v.label));
    const note = option.bareOnly ? el('span', { class: 'appearance-menu-note' }, APPEARANCE_NOTE) : null;
    if (note) note.hidden = true;
    const row = el('div', { class: 'appearance-menu-row', 'data-option': option.id },
      el('span', { class: 'appearance-menu-label', id: labelId }, option.label),
      el('div', { class: 'appearance-menu-group', role: 'radiogroup', 'aria-labelledby': labelId }, radios),
      note);
    return { option, radios, note, row };
  });
  const panel = el('div', { class: 'appearance-menu', role: 'dialog', 'aria-label': 'Appearance' },
    rows.map((r) => r.row));

  // Checked state, roving tabindex and the notes, from the stored values.
  function sync() {
    const bareHidden = getAppearance('railBg', { storage }) !== 'shown';
    for (const r of rows) {
      const value = read(r.option);
      for (const radio of r.radios) {
        const on = radio.getAttribute('data-value') === value;
        radio.setAttribute('aria-checked', on ? 'true' : 'false');
        radio.setAttribute('tabindex', on ? '0' : '-1');
        radio.classList.toggle('is-checked', on);
      }
      if (r.note) r.note.hidden = bareHidden;
    }
    anchor().setAttribute?.('aria-expanded', 'true');
  }

  function place() {
    const rect = anchor().getBoundingClientRect();
    const width = panel.offsetWidth || MENU_WIDTH_PX;
    const maxLeft = Math.max(EDGE_PX, window.innerWidth - width - EDGE_PX);
    panel.style.top = `${Math.round(rect.bottom + GAP_PX)}px`;
    panel.style.left = `${Math.round(Math.min(maxLeft, Math.max(EDGE_PX, rect.right - width)))}px`;
  }

  let leaving = false; // the last key was a Tab that takes the focus out of the menu

  function choose(r, index, { focus = false } = {}) {
    const radio = r.radios[index];
    setAppearance(r.option.id, r.option.values[index].value, opts);
    sync();
    place(); // Spacing and Rail background move the top bar
    if (focus) radio.focus();
  }

  for (const r of rows) {
    r.radios.forEach((radio, i) => {
      radio.addEventListener('click', () => choose(r, i));
      radio.addEventListener('keydown', (ev) => {
        const n = r.radios.length;
        // Tab past the last row / Shift+Tab before the first leaves the menu: the
        // browser moves the focus (nothing is prevented); the focusout below closes it.
        leaving = ev.key === 'Tab' && (ev.shiftKey ? r === rows[0] : r === rows[rows.length - 1]);
        let to = null;
        if (ev.key === 'ArrowRight' || ev.key === 'ArrowDown') to = (i + 1) % n;
        else if (ev.key === 'ArrowLeft' || ev.key === 'ArrowUp') to = (i - 1 + n) % n;
        else if (ev.key === 'Home') to = 0;
        else if (ev.key === 'End') to = n - 1;
        else if (ev.key === ' ' || ev.key === 'Spacebar' || ev.key === 'Enter') to = i;
        if (to === null) return;
        ev.preventDefault();
        choose(r, to, { focus: true });
      });
    });
  }

  function close({ refocus = false } = {}) {
    if (current?.panel !== panel) return;
    current = null;
    panel.remove();
    document.removeEventListener('click', onDocClick, true);
    document.removeEventListener('keydown', onKeydown);
    window.removeEventListener('hashchange', onNavigate);
    window.removeEventListener('resize', place);
    const live = anchor();
    live.setAttribute?.('aria-expanded', 'false');
    if (refocus) live.focus?.();
  }
  function onDocClick(ev) {
    if (panel.contains(ev.target) || anchor().contains(ev.target)) return; // the button toggles for itself
    close();
  }
  function onKeydown(ev) {
    if (ev.key === 'Escape') close({ refocus: true });
  }
  function onNavigate() { close(); }
  panel.addEventListener('focusout', (ev) => {
    const to = ev.relatedTarget;
    if (to && (panel.contains(to) || anchor().contains(to))) return; // inside, or on the button: its click decides
    // No target: the window lost focus, or the focus went to the browser itself
    // (Tab past the last row) — only that Tab closes it; a click is judged by onDocClick.
    if (!to && !leaving) return;
    close();
  });

  current = { close, panel };
  sync();
  document.body.append(panel);
  place();
  document.addEventListener('click', onDocClick, true);
  document.addEventListener('keydown', onKeydown);
  window.addEventListener('hashchange', onNavigate);
  window.addEventListener('resize', place);
  rows[0]?.radios.find((x) => x.getAttribute('tabindex') === '0')?.focus();
  return close;
}
