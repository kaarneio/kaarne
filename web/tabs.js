// SPDX-License-Identifier: AGPL-3.0-or-later
// The tab-strip mechanism of the workspace desktop. The workers rail and the
// composable inner-desktop card arrangement are separate; nothing here
// builds toward either.
//
// Model: exactly one non-closable "live" tab always exists — it's whatever
// app.js's router last navigated to, and it's the one tab whose hash is
// mirrored in location.hash (see app.js's paintLive/tabTitleFor). Any number
// of "pinned" tabs can be opened alongside it via openTab(): each gets a
// view mounted once into its own node and kept alive — display:none, not
// torn down — while inactive, so switching back to it is a pure re-show,
// never a rebuild (scroll position, in-progress form state, whatever a view
// put in that node all survive the round trip).
//
// A plain click on any in-app link changes location.hash, which always
// drives the LIVE tab (app.js's route() calls focusLive() on every
// navigation) — so nav "always affects/shows the live tab", exactly the
// same as it did before this file existed, for anyone who never opens a
// second tab (requirement: additive, not a breaking change).
//
// A pinned tab is NOT a frozen snapshot
// of the live address any more: it has its own hash (always with its own
// ?scope=) and its own scope, kept in pinnedTab.js. Its record's `hash`
// is that tab's CURRENT address — a link or ctx.navigate() inside the tab
// moves it (setHash below) and re-renders it in place; the live tab and the
// location bar are not touched. The dedupe key of openTab is that hash, so
// the same link under two scopes is two tabs.
//
// Teardown: closeTab() drops the record and calls an optional teardown()
// on it. No current view attaches anything OUTSIDE its own mounted node
// (checked: no view under web/views/ uses setInterval or a window/document-
// level addEventListener) — closing a tab today is just "remove this node
// from the DOM," which takes any node-scoped listeners with it for free.
// The teardown hook exists so the first view that DOES need explicit
// cleanup has somewhere to put it (pass it as the 4th field on whatever
// mount() resolves — see openTab below) instead of leaking.

import { el } from './dom.js';

const LIVE_ID = '__live__';

let tabs = [{
  id: LIVE_ID, hash: null, title: 'Loading…',
  node: el('div', {}), crumbSlot: el('div', {}), actionsSlot: el('div', {}),
  closable: false, teardown: null,
}];
let activeId = LIVE_ID;
let lastPaintedId = LIVE_ID;
let repaint = () => {};
let tabSeq = 0;

// Installed once by app.js at startup — every mutator below calls this
// after touching `tabs`/`activeId` so the shell re-renders from the new
// state. Kept as an injected callback (not an import of app.js) so this
// module stays a generic, app-agnostic tab-strip mechanism.
export function onRepaint(fn) { repaint = fn; }

// Called on every real navigation (route()'s hashchange handler), before
// that navigation's content is ready — so if a pinned tab was showing, the
// screen already knows a plain nav should land back on the live tab once
// paintLive() actually repaints.
export function focusLive() { activeId = LIVE_ID; }

export function setLive(hash, title, node, crumbSlot, actionsSlot) {
  tabs[0] = { id: LIVE_ID, hash, title, node, crumbSlot, actionsSlot, closable: false, teardown: null };
}

export function updateTitle(id, title) {
  if (!title) return;
  const t = tabs.find((x) => x.id === id);
  if (t) t.title = title;
}

// mount(node, {crumbSlot, actionsSlot, setHash}, retitle) does the actual view
// render — app.js supplies it since only app.js knows how to resolve a
// hash to a route/view. retitle(title) lets the mount refine the tab's
// label once real content (e.g. a breadcrumb) is in, same as the live tab's
// own title gets set from its crumbSlot after render.
export function openTab(hash, title, mount) {
  const existing = tabs.find((t) => t.closable && t.hash === hash);
  if (existing) { activeId = existing.id; repaint(); return; }

  const id = 'tab-' + (++tabSeq);
  const node = el('div', {});
  const crumbSlot = el('div', {});
  const actionsSlot = el('div', {});
  const record = { id, hash, title: title || hash, node, crumbSlot, actionsSlot, closable: true, teardown: null };
  tabs.push(record);
  activeId = id;
  repaint();

  const retitle = (t) => { updateTitle(id, t); if (tabs.includes(record)) repaint(); };
  // The tab's own address moves when the tab navigates (pinnedTab.js): keep the record, and with it
  // the dedupe key, in step.
  const setHash = (h) => { record.hash = h; };
  Promise.resolve(mount(node, { crumbSlot, actionsSlot, setHash }, retitle)).then((maybeTeardown) => {
    if (typeof maybeTeardown === 'function') record.teardown = maybeTeardown;
    if (tabs.includes(record)) repaint();
  });
}

// The live tab's current address (stripped of ?scope=, as route() stores it) and a way
// to bring it to the front — a notification whose target IS what the live tab shows focuses it, not a twin.
export function liveHash() { return tabs[0].hash; }
export function showLive() { activate(LIVE_ID); }

export function activate(id) {
  if (activeId === id || !tabs.some((t) => t.id === id)) return;
  activeId = id;
  repaint();
}

export function closeTab(id) {
  const i = tabs.findIndex((t) => t.id === id);
  if (i <= 0) return; // index 0 is always the live tab — never closes
  const [closed] = tabs.splice(i, 1);
  closed.teardown?.();
  if (activeId === id) activeId = tabs[i - 1].id;
  repaint();
}

// Roving tabindex (the WAI-ARIA tabs pattern, same as views/sessionTabStrip.js):
// the label button IS the role=tab (the wrapper is presentational, so a tab
// never contains another control), only the active one is a Tab stop, and
// Left/Right (wrapping) / Home / End move focus among the labels. Manual
// activation: Enter/Space on a focused label presses it, as for any button.
// The close buttons stay ordinary Tab stops outside the roving set.
//
// Every repaint rebuilds the strip, which would drop a keyboard user's focus
// to <body> the moment they pressed Enter on a tab: a label pressed from the
// keyboard (a click with detail 0) re-takes focus on its rebuilt twin.
let refocusTabId = null;
function stripNode() {
  if (tabs.length <= 1) return null;
  const labels = [];
  const focusLabel = (idx) => {
    const target = labels[idx];
    if (!target) return;
    labels.forEach((l, i) => l.setAttribute('tabindex', i === idx ? '0' : '-1'));
    target.focus();
  };
  const strip = el('div', { class: 'view-tabs', role: 'tablist', 'aria-label': 'Open tabs' },
    tabs.map((t, i) => {
      const selected = t.id === activeId;
      const label = el('button', {
        class: 'view-tab-label', type: 'button', role: 'tab', title: t.title,
        'aria-selected': selected ? 'true' : 'false', tabindex: selected ? '0' : '-1',
        onclick: (ev) => { if (ev.detail === 0 && t.id !== activeId) refocusTabId = t.id; activate(t.id); },
        onkeydown: (ev) => {
          const k = ev.key;
          if (k === 'ArrowRight') { ev.preventDefault(); focusLabel((i + 1) % labels.length); }
          else if (k === 'ArrowLeft') { ev.preventDefault(); focusLabel((i - 1 + labels.length) % labels.length); }
          else if (k === 'Home') { ev.preventDefault(); focusLabel(0); }
          else if (k === 'End') { ev.preventDefault(); focusLabel(labels.length - 1); }
        },
      }, t.title);
      labels.push(label);
      if (refocusTabId === t.id) { refocusTabId = null; queueMicrotask(() => label.focus()); }
      return el('div', { class: 'view-tab' + (selected ? ' active' : ''), role: 'presentation' },
        label,
        t.closable
          ? el('button', { class: 'view-tab-close', type: 'button', 'aria-label': `Close ${t.title}`, onclick: (ev) => { ev.stopPropagation(); closeTab(t.id); } }, '×')
          : null);
    }));
  return strip;
}

// Rebuilds the whole tab area from scratch — cheap: it's 3 thin wrapper
// divs plus one strip, and every persisted node/crumbSlot/actionsSlot is
// re-PARENTED, not re-created, so nothing a view mounted into them (form
// state, listeners) is disturbed. Called after every navigation, switch,
// open and close (see app.js's paintShellFromTabs).
//
// Scroll position needs its own explicit handling: this app scrolls the
// whole document (only .sidebar has its own overflow:auto — the content
// column doesn't), so a tab's "scroll position" isn't a property any DOM
// node keeps for free the way it would inside an overflow:auto pane.
// Whenever the active tab actually CHANGES, the outgoing tab's
// window.scrollY is stashed on its record before the switch, and the
// returned `scrollTo` tells the caller (app.js, after it appends the new
// content) where to put the incoming tab's — 0 for a tab that's never been
// left before, otherwise wherever it was standing when you last tabbed
// away. A same-tab repaint (a real navigation, a loading placeholder, a
// refresh) leaves `scrollTo` null — nothing here fights the browser's own
// default scroll handling for those, matching this app's behavior before
// tabs existed.
export function render() {
  let scrollTo = null;
  if (lastPaintedId !== activeId) {
    const outgoing = tabs.find((t) => t.id === lastPaintedId);
    if (outgoing) outgoing.scrollY = window.scrollY;
    const incoming = tabs.find((t) => t.id === activeId);
    scrollTo = incoming?.scrollY ?? 0;
    lastPaintedId = activeId;
  }

  const host = el('div', { class: 'view-host' },
    tabs.map((t) => { t.node.hidden = t.id !== activeId; return t.node; }));
  const crumbHost = el('div', { class: 'content-bar-breadcrumb' },
    tabs.map((t) => { t.crumbSlot.hidden = t.id !== activeId; return t.crumbSlot; }));
  const actionsHost = el('div', { class: 'content-bar-actions' },
    tabs.map((t) => { t.actionsSlot.hidden = t.id !== activeId; return t.actionsSlot; }));
  return { node: el('div', {}, stripNode(), host), crumbSlot: crumbHost, actionsSlot: actionsHost, scrollTo };
}
