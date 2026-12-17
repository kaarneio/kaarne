// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/panelLayout.js — the pure (no DOM) half of the panel kit.
//
// A panel layout is "which of N panels are expanded / collapsed / hidden,
// and how the expanded ones share the height" for ONE surface, persisted per
// browser (layout per browser, one per surface, localStorage).
// panels.js (the DOM half) renders it; this file only holds the state, the
// transitions and the persistence, so all of it is testable without a DOM.
//
// Generic on purpose: nothing here knows what a "session" is —
// the orchestrator board can reuse it with its own storageKey and panel ids.
//
// Persisted shape, through web/ui/prefs.js's pref():
//   { v:1, header: <bool>, panels: { <id>: { state, weight } } }
// Reading is forgiving: a stored id that is not live is not shown (it is kept
// aside, see ensure()), a panel missing from storage takes its default, a
// corrupt/foreign payload means all defaults, and a failed write is tolerated
// (the layout just doesn't persist).
//
// Dynamic set: the live ids can change after creation. ensure(id)
// adds one (applying its stored state when there is one), forget(id) removes
// it from the live set. Stored entries of ids that are not live are KEPT on
// write — capped at the DORMANT_MAX most recently live — so a lane that
// disappears and comes back finds its state again.

import { pref } from './prefs.js';

export const PANEL_STATES = ['expanded', 'collapsed', 'hidden'];

const STORAGE_VERSION = 1;
const WEIGHT_MIN = 0.05;
const WEIGHT_MAX = 100;
const DORMANT_MAX = 50; // stored entries of non-live ids that survive a write

function validState(s) { return PANEL_STATES.includes(s); }
function validWeight(w) { return typeof w === 'number' && Number.isFinite(w) && w > 0; }
function clampWeight(w) { return Math.min(WEIGHT_MAX, Math.max(WEIGHT_MIN, w)); }

// createPanelLayout({ storageKey, panels: [{ id, defaultState, defaultWeight }],
//                     accordion? })
//
// accordion (also togglable later via setAccordion): when on, expanding a
// panel other than the FIRST collapses every other expanded non-first panel.
// The first panel is exempt (it is the "main" one in the reference layouts).
// It acts on transitions only — turning accordion on never rewrites an
// existing layout by itself (a window resize must not eat the user's layout).
export function createPanelLayout({ storageKey, panels = [], accordion = false } = {}) {
  const order = [];
  const defaults = new Map(); // id -> { state, weight }
  for (const p of panels) {
    if (!p || typeof p.id !== 'string' || defaults.has(p.id)) continue;
    order.push(p.id);
    defaults.set(p.id, {
      state: validState(p.defaultState) ? p.defaultState : 'expanded',
      weight: validWeight(p.defaultWeight) ? clampWeight(p.defaultWeight) : 1,
    });
  }

  const store = storageKey ? pref(storageKey) : null;
  const current = new Map(); // id -> { state, weight }
  const dormant = new Map(); // stored entries of non-live ids, oldest first
  let header = false;
  let accordionOn = Boolean(accordion);
  let soloSnapshot = null; // Map id -> state, in memory only
  const listeners = new Set();

  function loadStored() {
    for (const id of order) current.set(id, { ...defaults.get(id) });
    if (!store) return;
    let parsed;
    try {
      const raw = store.get();
      parsed = raw == null ? null : JSON.parse(raw);
    } catch {
      return; // corrupt JSON (or unreadable storage) -> defaults
    }
    if (!parsed || typeof parsed !== 'object' || parsed.v !== STORAGE_VERSION) return;
    header = parsed.header === true;
    const stored = parsed.panels;
    if (!stored || typeof stored !== 'object') return;
    for (const id of Object.keys(stored)) {
      const s = stored[id];
      if (!s || typeof s !== 'object') continue;
      const entry = current.get(id);
      if (entry) { // a live id takes the stored fields that are valid
        if (validState(s.state)) entry.state = s.state;
        if (validWeight(s.weight)) entry.weight = clampWeight(s.weight);
      } else if (validState(s.state) && validWeight(s.weight)) {
        dormant.set(id, { state: s.state, weight: clampWeight(s.weight) });
      }
    }
    trimDormant();
  }

  function trimDormant() {
    while (dormant.size > DORMANT_MAX) dormant.delete(dormant.keys().next().value);
  }

  function snapshot() {
    const out = {};
    for (const id of order) {
      const e = current.get(id);
      out[id] = { state: e.state, weight: e.weight };
    }
    return { v: STORAGE_VERSION, header, panels: out };
  }

  // What is written: the dormant entries first (oldest first), then the live
  // ones. Listeners and snapshot() see the live ids only.
  function serialize() {
    const out = {};
    for (const [id, e] of dormant) out[id] = { state: e.state, weight: e.weight };
    return { ...snapshot(), panels: { ...out, ...snapshot().panels } };
  }

  function changed() {
    if (store) store.set(JSON.stringify(serialize()));
    const snap = snapshot();
    for (const fn of [...listeners]) {
      try { fn(snap); } catch { /* a listener's bug must not wedge the layout */ }
    }
  }

  function get(id) { return current.get(id)?.state; }
  function getWeight(id) { return current.get(id)?.weight; }

  // Applies the accordion rule for a panel that just became expanded.
  function enforceAccordion(id) {
    if (!accordionOn || order.indexOf(id) <= 0) return;
    for (const other of order.slice(1)) {
      const e = current.get(other);
      if (other !== id && e.state === 'expanded') e.state = 'collapsed';
    }
  }

  function applyState(id, state) {
    const e = current.get(id);
    if (!e || !validState(state) || e.state === state) return false;
    e.state = state;
    if (state === 'expanded') enforceAccordion(id);
    return true;
  }

  function set(id, state) {
    if (applyState(id, state)) changed();
  }

  // hidden -> expanded, anything else -> hidden.
  function toggleShown(id) {
    const e = current.get(id);
    if (e) set(id, e.state === 'hidden' ? 'expanded' : 'hidden');
  }

  // expanded <-> collapsed (a hidden panel is brought back expanded).
  function toggleCollapsed(id) {
    const e = current.get(id);
    if (e) set(id, e.state === 'expanded' ? 'collapsed' : 'expanded');
  }

  function isSoloShape(id) {
    return order.every((o) => (o === id ? current.get(o).state === 'expanded' : current.get(o).state === 'hidden'));
  }

  // Expands only `id` (everything else hidden), remembering the previous
  // layout in memory. Solo-ing the already-solo panel — or restore() — puts
  // the previous layout back. Switching solo from one panel to another keeps
  // the ORIGINAL snapshot (the layout from before any solo).
  function solo(id) {
    if (!current.has(id)) return;
    if (soloSnapshot && isSoloShape(id)) { restore(); return; }
    if (!soloSnapshot) soloSnapshot = new Map(order.map((o) => [o, current.get(o).state]));
    let any = false;
    for (const o of order) any = applyState(o, o === id ? 'expanded' : 'hidden') || any;
    if (any) changed();
  }

  function restore() {
    if (!soloSnapshot) return;
    const snap = soloSnapshot;
    soloSnapshot = null;
    let any = false;
    for (const [id, state] of snap) {
      const e = current.get(id);
      if (e && e.state !== state) { e.state = state; any = true; }
    }
    if (any) changed();
  }

  function setWeight(id, w) {
    const e = current.get(id);
    if (!e || !validWeight(w)) return;
    const next = clampWeight(w);
    if (e.weight === next) return;
    e.weight = next;
    changed();
  }

  function headerCollapsed() { return header; }
  // Adds `id` at the end of the live set; a stored state for it wins over the
  // default. Returns true when it was added, false when it was already live.
  function ensure(id, { defaultState, defaultWeight } = {}) {
    if (typeof id !== 'string' || current.has(id)) return false;
    const entry = {
      state: validState(defaultState) ? defaultState : 'expanded',
      weight: validWeight(defaultWeight) ? clampWeight(defaultWeight) : 1,
    };
    const kept = dormant.get(id);
    if (kept) { entry.state = kept.state; entry.weight = kept.weight; dormant.delete(id); }
    order.push(id);
    defaults.set(id, { ...entry });
    current.set(id, entry);
    changed();
    return true;
  }

  // Removes `id` from the live set; its state stays stored (most recent last).
  function forget(id) {
    const e = current.get(id);
    if (!e) return false;
    order.splice(order.indexOf(id), 1);
    current.delete(id);
    defaults.delete(id);
    dormant.delete(id);
    dormant.set(id, { state: e.state, weight: e.weight });
    trimDormant();
    changed();
    return true;
  }

  function setHeaderCollapsed(b) {
    const next = Boolean(b);
    if (header === next) return;
    header = next;
    changed();
  }

  function setAccordion(b) { accordionOn = Boolean(b); }
  function isAccordion() { return accordionOn; }
  function isSoloed() { return soloSnapshot != null; }

  function subscribe(fn) {
    listeners.add(fn);
    return () => listeners.delete(fn);
  }

  loadStored();

  return {
    get, getWeight, set, ensure, forget, toggleShown, toggleCollapsed, solo, restore, setWeight,
    headerCollapsed, setHeaderCollapsed, subscribe, snapshot,
    setAccordion, isAccordion, isSoloed,
    ids: () => [...order],
  };
}
