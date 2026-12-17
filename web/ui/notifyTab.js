// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/notifyTab.js — open a dashboard notification in its own tab.
//
// A click on a dashboard notification (the rail's bell feed, the Overview's notification / Needs rows,
// the board's Needs-you rows) does not replace the view you were on, so you do not lose what you were doing.
// A PLAIN click opens the target as its own dashboard tab (tabs.js / pinnedTab.js — the tab model
// already takes any '#/…' address) and switches to it; the previous view stays as its own tab.
//
//   - A modified click (Ctrl / Cmd / Shift / Alt) or a non-primary button never goes through the
//     preference: on a link it is left to the existing handlers (app.js opens a pinned tab for
//     Ctrl/Cmd-click and middle-click, the browser keeps everything else).
//   - The target already open in a tab: tabs.openTab() focuses that tab instead of opening a second one
//     (app.js openNotificationTab() also focuses the live tab when the target IS its current address).
//   - The per-person preference "Open notifications in a new tab" (Settings -> Me) defaults ON; OFF is
//     in-place navigation. A preference, not a secret: localStorage, same tier as the theme
//     and the "Going stale" threshold.
//   - The phone twin (web/m/) does not import this file.
//
// Anchors that are notification targets carry NOTIFY_ATTR; ONE capture listener in app.js
// (installNotifyClicks) routes them. Buttons (the bell feed) call followNotification().
//
// Kit-only: no view import. The opener (app.js openInTab) is injected, so this stays unit-testable.

import { pref } from './prefs.js';
import { sameScope, scopeFromHash, stripScope } from './scope.js';

export const NOTIFY_KEY = 'kaarne.notifications.openInTab';
export const NOTIFY_ATTR = 'data-notify';

const stored = pref(NOTIFY_KEY);

// Default ON: only an explicit '0' turns it off (an unreadable value keeps the default).
export const openInTabPref = {
  get() { return stored.get() !== '0'; },
  set(on) { stored.set(on ? '1' : '0'); },
};

// A click that asks for something else than "the normal follow".
export function isModifiedClick(ev) {
  return Boolean(ev && (ev.button > 0 || ev.ctrlKey || ev.metaKey || ev.shiftKey || ev.altKey));
}

// 'tab'     plain click, preference on  -> open the target in a new dashboard tab
// 'inplace' plain click, preference off -> today's navigation
// 'native'  a modified / non-primary click -> not ours (links: app.js's Ctrl/middle-click and the browser)
export function notifyClickMode(ev, enabled = openInTabPref.get()) {
  if (isModifiedClick(ev)) return 'native';
  return enabled ? 'tab' : 'inplace';
}

let opener = null;
// app.js: openNotificationTab(hash, title, ev) — opens (or focuses) the tab for `hash`.
export function setNotifyOpener(fn) { opener = typeof fn === 'function' ? fn : null; }

// For a notification that is a button (the bell feed): route the click. Returns the mode taken, and
// calls `navigate(hash)` (the caller's in-place navigation) when it does not open a tab. A modified
// click on a button has no native behaviour, so it means what Ctrl-click means on every in-app link:
// a dashboard tab (independent of the preference, which only governs the plain click).
export function followNotification(ev, hash, title, { navigate, enabled = openInTabPref.get() } = {}) {
  const mode = notifyClickMode(ev, enabled);
  if ((mode === 'tab' || mode === 'native') && opener) {
    opener(hash, title, ev);
    return 'tab';
  }
  navigate?.(hash);
  return 'inplace';
}

// The capture listener's decision for a click on a marked anchor: the { hash, title } to open in a tab,
// or null when the click is not ours (modified, preference off, not a notification anchor, no hash).
export function notifyAnchorTarget(ev, enabled = openInTabPref.get()) {
  if (notifyClickMode(ev, enabled) !== 'tab') return null;
  const a = ev.target?.closest?.(`a[${NOTIFY_ATTR}]`);
  const href = a?.getAttribute?.('href');
  if (!href || !href.startsWith('#/') || a.getAttribute('target') === '_blank') return null;
  // The row's own title reads better as a tab label than the link text ("Answer"); the view's breadcrumb refines it.
  // The Needs-you list's row and card have no li: the row's title cell, the card's title band.
  const named = a.closest?.('li')?.querySelector?.('.attn-title') ?? a.querySelector?.('.attn-title')
    ?? a.closest?.('.nx-r')?.querySelector?.('.ppr-tx') ?? a.closest?.('.nx-card')?.querySelector?.('.ppr-ctitle');
  return { hash: href, title: ((named ?? a).textContent || '').trim() };
}

// Open (or focus) the tab for a notification's target. `full` is the scoped address (pinHash(hash, scope)).
// The target being exactly what the live tab shows focuses the live tab; any other target goes to
// openTab(full, title), which focuses an already-open tab with that address or opens a new one.
// `liveAddress` is the live tab's scoped address (null while it is still loading).
export function openNotification(full, title, { liveAddress = null, showLive, openTab }) {
  if (liveAddress && stripScope(full) === stripScope(liveAddress)
    && sameScope(scopeFromHash(full), scopeFromHash(liveAddress))) {
    showLive();
    return 'live';
  }
  openTab(full, title);
  return 'tab';
}

