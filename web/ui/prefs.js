// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/prefs.js — localStorage-backed preferences, in place of the
// hand-rolled get/set/try-catch triplets (THEME_KEY/SIDEBAR_KEY/SIDEBAR_WIDTH_KEY in app.js,
// COLLAPSED_KEY/VIEW_KEY/HEIGHT_KEY in orchestratorBar.js, COLLAPSED_KEY/WIDTH_KEY/ACTIVE_KEY
// in rightRail.js, SEEN_KEY in orchestratorBoard.js/notificationsTenant.js/orchestratorBar.js).
// "A preference, not a secret" tier throughout (app.js's own framing) —
// never anything sensitive, never server-authoritative.
//
// Every stored name of the web goes through the storage-key helper at the end
// of this file: a caller names the key ('kaarne.*') and the helper reads, writes
// and removes exactly that name.
//
// Kit-only: no dom.js/view import — these are plain
// localStorage wrappers, nothing here builds a DOM node.

// pref(key, defaultValue, { storage }) — the base get/set pair every other helper here
// is built from. set(null) removes the key rather than writing "null".
export function pref(key, defaultValue = null, { storage } = {}) {
  const opts = storage ? { storage } : {};
  function get() {
    const raw = readKey(key, opts);
    return raw == null ? defaultValue : raw;
  }
  function set(value) {
    try {
      if (value == null) removeKey(key, opts);
      else writeKey(key, String(value), opts);
    } catch { /* storage full/disabled -- the preference just doesn't persist */ }
  }
  return { get, set };
}

// panelPrefs({collapsedKey, widthKey, ...}) — the rightRail.js/
// orchestratorBar.js/app.js sidebar-panel idiom: a collapse boolean plus a
// clamped numeric width (or height — the axis is the caller's own CSS
// concern, this just clamps a number), both localStorage-backed.
// collapsedDefault matters here: app.js's sidebar defaults OPEN,
// orchestratorBar.js/rightRail.js default COLLAPSED — both are real,
// intentional per-panel choices, not one right answer, so it's a param
// rather than a hardcoded direction.
export function panelPrefs({
  collapsedKey, widthKey, widthMin = 160, widthMax = 640, widthDefault = 280, collapsedDefault = false,
}) {
  const collapsedPref = pref(collapsedKey);
  const widthPref = pref(widthKey);
  return {
    isCollapsed() {
      const v = collapsedPref.get();
      if (v == null) return collapsedDefault;
      return v === '1' || v === 'true';
    },
    setCollapsed(v) { collapsedPref.set(v ? '1' : '0'); },
    getWidth() {
      const saved = Number(widthPref.get());
      return saved >= widthMin && saved <= widthMax ? saved : widthDefault;
    },
    setWidth(w) { widthPref.set(String(Math.round(w))); },
  };
}

// seenMap(key) — orchestratorBoard.js's markSeen/isUnread(loadSeenMap),
// notificationsTenant.js's markSeen/isUnread(loadSeenMap), and
// orchestratorBar.js's own read-only copy of the same map, unified into one
// "keyed by id -> last-seen stamp" semantics: an id is unread when it has
// never been seen, or was last seen at an earlier stamp than `updatedAt`
// (never a bare seen/unseen boolean — a row that changed again after being
// seen must go unread again).
export function seenMap(key) {
  function load() {
    try { return JSON.parse(readKey(key) ?? '{}'); }
    catch { return {}; }
  }
  return {
    load,
    markSeen(id, stamp) {
      const seen = load();
      seen[id] = stamp;
      try { writeKey(key, JSON.stringify(seen)); } catch { /* storage full/disabled -- unread tracking degrades, nothing else does */ }
    },
    isUnread(id, updatedAt) {
      const seen = load();
      const last = seen[id];
      return !last || (updatedAt && last < updatedAt);
    },
  };
}

// numberPref(key, defaultValue, {min, max}) — a per-person whole-number
// setting (the "Going stale" threshold in days) on the same
// pref() pair. get() falls back to the default when the key is unset or holds
// something that is not a number, and clamps to [min, max]; set() rounds and
// clamps, and set(null) or a non-number removes the key (back to the default).
export function numberPref(key, defaultValue, { min = -Infinity, max = Infinity } = {}) {
  const base = pref(key);
  const clamp = (n) => Math.min(max, Math.max(min, Math.round(n)));
  return {
    get() {
      const raw = base.get();
      const n = raw == null || raw === '' ? NaN : Number(raw);
      return Number.isFinite(n) ? clamp(n) : defaultValue;
    },
    set(value) {
      const n = value == null || value === '' ? NaN : Number(value);
      base.set(Number.isFinite(n) ? String(clamp(n)) : null);
    },
  };
}

// ==== the storage-key helper =========================================================================================
// A stored name is read, written and removed exactly as the caller spells it ('kaarne.' / 'kaarne-' prefix). A key stored
// under any other prefix is not read, not written and not removed: it is simply ignored.
// REGISTERED_KEYS / REGISTERED_FAMILIES list the names the web owns; BORN_NEW the keys added later. Both are kept
// for the registry audit in storageKeys.test.mjs and have no effect on how a name is read or written.

// Registered exact keys, localStorage unless marked.
const REGISTERED_KEYS = Object.freeze([
  // sign-in and the phone page
  'kaarne.token', // sessionStorage: the dashboard's token (api.js); the phone mirrors its device token here
  'kaarne.m.deviceToken', 'kaarne.m.deviceLabel', 'kaarne.m.signedOutReason', 'kaarne.m.workspace',
  // appearance and chrome
  'kaarne.theme', 'kaarne.chrome.railBg', 'kaarne.chrome.cards', 'kaarne.chrome.spacing', 'kaarne.content.headers',
  'kaarne.sidebar', 'kaarne.sidebar.width', 'kaarne.search.scope', 'kaarne.scope.v2', 'kaarne.scope.tree.collapsed',
  'kaarne-rail-collapsed', 'kaarne-rail-width', 'kaarne.rail.layout.v1',
  'kaarne.orchbar.collapsed', 'kaarne.orchbar.height', 'kaarne.orchbar.panels.v1',
  // seen maps and stamps
  'kaarne.notifications.seen', 'kaarne.notifications.openInTab', 'kaarne.orchestrator.seen', 'kaarne.orchestratorBoard.gateSeen',
  'kaarne.attention.startedSeen', 'kaarne.sessionView.reportSeen', 'kaarne.sessionView.seen.v1', 'kaarne.pinnedTasks.seen',
  'kaarne.agentQueries.lastOpened', 'kaarne.stale.days', 'kaarne.stale.snoozed',
  // views
  'kaarne.orchestrator.mode', 'kaarne.orchestrator.graphExpanded', 'kaarne.orchestrator.standalone.rect',
  'kaarne.orchestratorBoard.groupBy', 'kaarne.orchestratorBoard.orgHint', 'kaarne.orchestratorBoard.orgFold.v1',
  'kaarne.orchestratorBoard.hideEnded', 'kaarne.orchestratorBoard.layout.v1.cockpit.main',
  'kaarne.orchestratorBoard.layout.v1.cockpit.side', 'kaarne.orchestratorBoard.layout.v1.lanes',
  'kaarne.orchestratorBoard.layout.v1.lanes.set', 'kaarne.agentSessions.groupBy', 'kaarne.browse.mode', 'kaarne.wiki.view',
  'kaarne.plan-doc.full-length.v1', 'kaarne.work.marks.v1', 'kaarne.devices.pcAddress', 'kaarne.settings.roles.collapsed',
  'kaarne.releaseDetail.decision.layout.v1', 'kaarne.viewer.window.rect', 'kaarne.viewer.interactiveFolders.v1',
  'kaarne.kit.demo', 'kaarne.kit.demo.seen', 'kaarne.kit.panels', 'kaarne.kit.panels.flow', 'kaarne.kit.panels.grid',
  'kaarne.kit.panels.t1',
  // the mock's knobs (set by hand or by a scenario) and its pin list (sessionStorage)
  'kaarne.mock.storageBackend', 'kaarne.mock.storageWaiting', 'kaarne.mock.storageNoScheduler', 'kaarne.mock.webFingerprint',
  'kaarne.mock.commit', 'kaarne.mock.state', 'kaarne.mock.pinnedTasks',
]);

// Registered families (new-name prefixes): every key that starts with one is registered.
const REGISTERED_FAMILIES = Object.freeze([
  'kaarne.page.', // ui/page.js panelPage: 'kaarne.page.<key>.layout.v1', and the plan page's questions-before switch
  'kaarne.org.sub.', 'kaarne.settings.sub.', 'kaarne.releaseBuilder.gate.', 'kaarne.sessionView.layout.v1.',
  'kaarne.wiki.reviewed.', 'kaarne.settings.roles.collapsed.', 'kaarne.inboxDraft.', // the last is sessionStorage
  'kaarne.m.askSession.', 'kaarne.m.draft.reply.', 'kaarne.m.draft.channel.', 'kaarne.m.draft.answer.',
]);

export const REGISTRY = Object.freeze({ keys: REGISTERED_KEYS, families: REGISTERED_FAMILIES });

// Keys added after the registry was taken: used by their exact name.
export const BORN_NEW = Object.freeze([
  'kaarne.menu.areas.v1', 'kaarne.menu.areas.v2',
  'kaarne.needsYou.onlyMe', 'kaarne.needsYou.lane', 'kaarne.needsYou.hidden', 'kaarne.needsYou.quiet',
  'kaarne.needsYou.folds', 'kaarne.needsYou.seen',
]);

function areaOf(opts, fallback) { return opts && 'storage' in opts ? opts.storage : fallback(); }
const local = () => globalThis.localStorage;
const session = () => globalThis.sessionStorage;

export function isRegistered(name) {
  if (typeof name !== 'string') return false;
  return REGISTERED_KEYS.includes(name) || REGISTERED_FAMILIES.some((f) => name.startsWith(f));
}

// The name a read uses (also the name a `storage` event carries for a write of it).
export function storedName(name) { return name; }
// The names a write or a remove reaches, in order.
export function writtenNames(name) { return [name]; }
// True when a `storage` event's key is the read name of `name` (null = the whole storage was cleared: the caller decides).
export function isKeyEvent(eventKey, name) { return eventKey === name; }

// readKey / writeKey / removeKey(name, { storage = localStorage }). Errors of the storage propagate exactly as
// getItem / setItem / removeItem would (callers keep their own try/catch).
// No storage at all (a Node test without one, a browser that hides it) reads as null and writes nothing, like the
// `globalThis.localStorage?.getItem(...)` call sites this replaces.
export function readKey(name, opts = {}) {
  const storage = areaOf(opts, local);
  if (!storage) return null;
  return storage.getItem(name);
}
export function writeKey(name, value, opts = {}) {
  const storage = areaOf(opts, local);
  if (!storage) return;
  storage.setItem(name, value);
}
export function removeKey(name, opts = {}) {
  const storage = areaOf(opts, local);
  if (!storage) return;
  storage.removeItem(name);
}
export const readSessionKey = (name, opts = {}) => readKey(name, { ...opts, storage: session() });
export const writeSessionKey = (name, value, opts = {}) => writeKey(name, value, { ...opts, storage: session() });
export const removeSessionKey = (name, opts = {}) => removeKey(name, { ...opts, storage: session() });

// storageEntries({ name: value|null, ... }) — the seed function: the entries as raw storage names (a null value, a remove,
// rides along). Test harnesses, scenarios and memory stores seed through it.
export function storageEntries(entries) {
  const out = {};
  for (const [k, v] of Object.entries(entries ?? {})) out[k] = v;
  return out;
}
