// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/menuAreas.js — the menu's AREAS as a pure module.
// No DOM, no fetch: sideMenu.js draws what this module says.
//
// Direction C: every area is one row (chevron, icon, name, slot); the area in use opens into its card. This file holds
//   - the model:      areasModel(state)            the areas in order, each with its pages (`items`)
//   - the lookup:     areaOf(hash)                 which area a page belongs to
//   - the slot text:  areaSlot(area, live)         the one line a closed row shows
//   - the state:      loadAreas / saveAreas(storage), moved / toggled / pinToggled / isOpen, areaOrder — the hybrid rule
//   - the migration:  loadAreas reads areas.v1 once
//
// An area with items is expandable, one without is a single row (isExpandable); nothing else tells them apart, so Threads
// gets pages later by one entry in THREADS_ITEMS and keeps its key, its stored state and the menu code.
//
// OPEN QUESTIONS, each datum in ONE named place so a new ruling is a one-line change:
//   who sees Orchestrator › Sessions        -> showsSessionsRow(state)   (built: everyone)
//   the rows of the opened Configure area   -> CONFIGURE_ITEMS            (built: Hub, Settings)

import { explorerHref } from '../api.js';

export const MENU_AREAS_KEY = 'kaarne.menu.areas.v2';
export const LEGACY_AREAS_KEY = 'kaarne.menu.areas.v1'; // the v1 value (pinned / clicked / folded); read once, never written
// The ONE priority order (with Code after Work).
export const AREA_KEYS = ['overview', 'threads', 'orchestrator', 'work', 'code', 'knowledge', 'configure'];
// Overview and Threads are single rows, fixed first and second whatever is pinned (the hybrid rule).
export const FIXED_TOP = ['overview', 'threads'];

// --- address tests (exact) ---------------------------------------------------------------------------------------

// `base` itself, or `base` followed by a path segment or a query: '#/work/plans' takes '#/work/plans/x' and '#/work/plans?a=1'
// and never '#/work/plansfoo'.
function under(h, base) {
  return h === base || h.startsWith(`${base}/`) || h.startsWith(`${base}?`);
}

const ORCH_RESERVED = ['organisation', 'sessions']; // pages of the Orchestrator area that are not a session id
const ORCH_SESSION = /^#\/orchestrator\/([a-z0-9-]+)(?:\/standalone)?(?:\?.*)?$/;

// Board: the board (with or without its query) or one session's page; never Organisation or Sessions (today both Board and
// Organisation are marked: sideMenu.js:75 tests startsWith('#/orchestrator')).
function isBoard(h) {
  if (h === '#/orchestrator' || h.startsWith('#/orchestrator?')) return true;
  const m = ORCH_SESSION.exec(h);
  return m != null && !ORCH_RESERVED.includes(m[1]);
}

const wantsMemories = (h) => /[?&]tab=memories(?:&|$)/.test(h);

// --- the one place for each open question ------------------------------------------------------------------------

// Built: the row and its table for everyone, Select only for an admin.
// The alternative would be: return state.isAdmin === true;
export function showsSessionsRow(_state = {}) {
  return true;
}

// Built: two rows. One alternative would add Members & roles and Vaults & links;
// another would be an empty array (Configure then is a single row, like Overview).
export const CONFIGURE_ITEMS = [
  { key: 'hub', label: 'Hub', icon: 'apps', href: '#/configure', test: (h) => under(h, '#/configure') || h === '#/members', badge: null, all: true },
  { key: 'settings', label: 'Settings', icon: 'settings', href: '#/settings', test: (h) => under(h, '#/settings'), badge: null, all: true },
];

// Threads is expected to get pages of its own. Push an item here ({ key, label, icon, href, test, badge, all });
// the area is then expandable under the same key.
export const THREADS_ITEMS = [];

// --- the model ----------------------------------------------------------------------------------------------------

const copyItems = (items) => items.map((it) => ({ ...it }));

// state: app.js's state (workspace, project, scope, openQuestions, inboxUnread, releaseRedGates).
// -> [{ key, label, icon, href, test, badge, items: [{ key, label, icon, href, test, badge, all }], footer? }]
// `test(hash)` of an area is "the hash belongs to this area" (areaOf); `test` of an item is "this row is the page shown".
// Icon names: one name per row, none shared.
export function areasModel(state = {}) {
  const area = (key, label, icon, href, badge, items, footer) => {
    const a = { key, label, icon, href, test: (h) => areaOf(h) === key, badge, items };
    if (footer) a.footer = footer;
    return a;
  };
  const orchestratorItems = [
    { key: 'board', label: 'Board', icon: 'list', href: '#/orchestrator', test: isBoard, badge: null, all: true },
    ...(showsSessionsRow(state)
      ? [{ key: 'sessions', label: 'Sessions', icon: 'group', href: '#/orchestrator/sessions', test: (h) => under(h, '#/orchestrator/sessions'), badge: null, all: true }]
      : []),
    // The slot of this row (no chart / none in use / the chart's name / N charts) is handed in by the menu.
    { key: 'organisation', label: 'Organisation', icon: 'org', href: '#/orchestrator/organisation', test: (h) => under(h, '#/orchestrator/organisation'), badge: null, all: false },
  ];
  return [
    area('overview', 'Overview', 'dashboard', '#/overview', null, []),
    area('threads', 'Threads', 'notifications', '#/inbox', state.inboxUnread > 0 ? state.inboxUnread : null, copyItems(THREADS_ITEMS)),
    area('orchestrator', 'Orchestrator', 'terminal', '#/orchestrator', null, orchestratorItems,
      { label: '⚙ Configure…', href: '#/configure?section=orchestrator' }),
    area('work', 'Work', 'clipboard', '#/work', state.openQuestions > 0 ? state.openQuestions : null, [
      // The Releases board; its badge = red stage gates on the open release (app.js refreshReleaseGates).
      { key: 'releases', label: 'Releases', icon: 'flag', href: '#/work/releases', test: (h) => under(h, '#/work/releases') || under(h, '#/work/goals'), badge: state.releaseRedGates > 0 ? state.releaseRedGates : null, all: false },
      { key: 'changes', label: 'Changes', icon: 'diff', href: '#/work/changes', test: (h) => under(h, '#/work/changes'), badge: null, all: true },
      { key: 'plans', label: 'Plans', icon: 'plan', href: '#/work/plans', test: (h) => under(h, '#/work/plans'), badge: null, all: false },
      { key: 'tasks', label: 'Tasks', icon: 'check', href: '#/work/tasks', test: (h) => under(h, '#/work/tasks'), badge: null, all: false },
      { key: 'questions', label: 'Questions', icon: 'help', href: '#/work/questions', test: (h) => under(h, '#/work/questions'), badge: null, all: true },
    ]),
    area('code', 'Code', 'code', '#/code', null, [
      { key: 'explorer', label: 'Explorer', icon: 'folder', href: explorerHref(state), test: (h) => /^#\/repos\/\d+\/browse(?:\?.*)?$/.test(h) || h === '#/workspaces', badge: null, all: false },
      { key: 'atlas', label: 'Atlas', icon: 'hub', href: '#/atlas', test: (h) => under(h, '#/atlas'), badge: null, all: false },
      { key: 'freshness', label: 'Freshness', icon: 'clock', href: '#/freshness', test: (h) => under(h, '#/freshness'), badge: null, all: false },
      // The Jobs page; its chip in the top bar counts what is running or waiting.
      { key: 'jobs', label: 'Jobs', icon: 'jobs', href: '#/jobs', test: (h) => under(h, '#/jobs'), badge: null, all: false },
      // The Git row (lane gitworks-web) takes its place HERE, as the LAST row of Code; its icon name `git` is reserved.
    ]),
    area('knowledge', 'Knowledge', 'book', '#/knowledge', null, [
      { key: 'symbols', label: 'Symbols', icon: 'search', href: '#/search?tab=symbols', test: (h) => under(h, '#/search') && !wantsMemories(h), badge: null, all: false },
      { key: 'memories', label: 'Memories', icon: 'memory', href: '#/search?tab=memories', test: (h) => under(h, '#/search') && wantsMemories(h), badge: null, all: false },
      // Renamed from Sessions (the agent sessions table moved to Orchestrator › Sessions); the address stays.
      { key: 'sittings', label: 'Sittings', icon: 'person', href: '#/sessions', test: (h) => under(h, '#/sessions'), badge: null, all: false },
      { key: 'wiki', label: 'Wiki', icon: 'wiki', href: '#/wiki', test: (h) => under(h, '#/wiki'), badge: null, all: false },
      { key: 'journals', label: 'Journals', icon: 'history', href: '#/journals', test: (h) => under(h, '#/journals'), badge: null, all: false },
    ]),
    area('configure', 'Configure', 'tune', '#/configure', null, copyItems(CONFIGURE_ITEMS)),
  ];
}

export const isExpandable = (area) => Array.isArray(area?.items) && area.items.length > 0;

// The rows that can be "the active page": an area's items, or the area itself when it has none.
export function leafRows(model) {
  return model.flatMap((a) => (isExpandable(a) ? a.items : [a]));
}

// The key of the one active leaf row for `hash` (null when no row is lit, e.g. the #/work overview).
export function activeRowKey(model, hash) {
  const h = typeof hash === 'string' ? hash : '';
  const hit = [];
  for (const a of model) {
    if (isExpandable(a)) { for (const it of a.items) if (it.test(h)) hit.push(`${a.key}/${it.key}`); }
    else if (a.test(h)) hit.push(a.key);
  }
  return hit.length === 1 ? hit[0] : hit.length === 0 ? null : hit.join(',');
}

// --- which area a page belongs to ---------------------------------------------------------------------------------

// -> an area key, or null for a page that belongs to none (#/status, #/view, #/kit, ...).
export function areaOf(hash) {
  if (typeof hash !== 'string' || !hash.startsWith('#/')) return null;
  const seg = hash.slice(2).split(/[/?]/)[0];
  switch (seg) {
    case 'overview': return 'overview';
    case 'orchestrator': return 'orchestrator';
    case 'work': return 'work'; // plans, goals, releases, changes, tasks, questions, the overview
    case 'code': case 'atlas': case 'freshness': case 'jobs': return 'code';
    case 'repos': return /^#\/repos\/\d+\/browse(?:\?.*)?$/.test(hash) ? 'code' : null;
    case 'knowledge': case 'search': case 'sessions': case 'wiki': case 'journals': return 'knowledge'; // #/sessions/:id too
    case 'inbox': return 'threads'; // #/inbox/:id too
    case 'configure': case 'settings': case 'members': return 'configure'; // #/settings/* too
    case 'workspaces': return hash === '#/workspaces' ? 'code' : 'configure'; // the list is the Explorer's door when the scope is All; #/workspaces/:slug is a workspace page
    default: return null;
  }
}

// --- the slot of a closed row -------------------------------------------------------------------------------------

// live = { running, openQuestions, unread }: counts the menu already has (running = rows with status running that are not quick
// chats, see liveOf). -> { text, attention }. The Organisation row's slot is not here: the menu hands it in.
export function areaSlot(area, live = {}) {
  const a = typeof area === 'string' ? areasModel({}).find((x) => x.key === area) : area;
  const num = (n) => (Number.isFinite(n) && n > 0 ? Math.floor(n) : 0);
  const names = (x) => (x?.items ?? []).map((it) => it.label).join(' · ');
  switch (a?.key) {
    case 'orchestrator': return { text: `${num(live.running)} live`, attention: false };
    case 'work': {
      const n = num(live.openQuestions);
      return n > 0 ? { text: `${n} ${n === 1 ? 'question waits' : 'questions wait'}`, attention: true } : { text: names(a), attention: false };
    }
    case 'code': case 'knowledge': return { text: names(a), attention: false };
    case 'threads': return { text: `${num(live.unread)} unread`, attention: num(live.unread) > 0 };
    case 'configure': return { text: 'the hub', attention: false };
    default: return { text: '', attention: false };
  }
}

// The counts areaSlot reads, from the session rows (the shared sessionStore) and app.js's state.
export function liveOf(rows, state = {}) {
  let running = 0;
  for (const r of Array.isArray(rows) ? rows : []) if (r && r.status === 'running' && !r.isQuick) running++;
  return { running, openQuestions: state.openQuestions > 0 ? state.openQuestions : 0, unread: state.inboxUnread > 0 ? state.inboxUnread : 0 };
}

// --- the hybrid rule ("The hybrid menu it is") -----------------------
// State: { pinned, open, last } — arrays of area keys; `last` the area the last painted page belonged to.
//   open   every area drawn open, pinned or not, on every page and after a reload, until the user folds it. There is no
//          `folded` list: an area with pages that is not in `open` is folded.
//   pinned decides the PLACE only (areaOrder). A pin does not open an area, an unpin does not fold it.
// Every function here is pure and returns a NEW state when something changed and the SAME object when nothing did.

export function defaultAreas() {
  return { pinned: [], open: [], last: null };
}

const without = (list, key) => list.filter((k) => k !== key);
const withKey = (list, key) => (list.includes(key) ? list : [...list, key]);

// The areas that have pages (and so can be open or folded); read off the model so THREADS_ITEMS needs no change here.
const hasPages = (key) => areasModel({}).some((a) => a.key === key && isExpandable(a));

// `inUse` is accepted and ignored (the shape of the rule before the hybrid): being in use opens nothing by itself.
export function isOpen(state, area, _inUse) {
  return state.open.includes(area);
}

// The drawn order: the fixed areas (Overview, Threads), then the pinned areas, then the others, each group in the one
// priority order. Reads only `state.pinned`, so nothing but a pin or an unpin changes a place.
//   keys: the keys to order (default AREA_KEYS); a key the priority list does not know is drawn last, in the order given.
export function areaOrder(state, keys = AREA_KEYS) {
  const pinned = Array.isArray(state?.pinned) ? state.pinned : [];
  const rank = (k) => { const i = AREA_KEYS.indexOf(k); return i === -1 ? AREA_KEYS.length : i; };
  const group = (k) => (FIXED_TOP.includes(k) ? 0 : pinned.includes(k) ? 1 : 2);
  return keys.map((k, i) => ({ k, i })).sort((a, b) => group(a.k) - group(b.k) || rank(a.k) - rank(b.k) || a.i - b.i).map((x) => x.k);
}

// A model (areasModel) in the drawn order.
export function orderAreas(model, state) {
  const order = areaOrder(state, model.map((a) => a.key));
  return order.map((k) => model.find((a) => a.key === k));
}

// The page changed to one of `area` (areaOf(hash)). Getting to a page of ANOTHER area opens that area when it has pages;
// nothing closes and nothing changes place. The same area again (a reload paints the same hash, a move inside the
// area) changes nothing, so an area in use that the user folded stays folded: that is what `last` is stored for. A page that
// belongs to no area (null) is no move. On a first visit (nothing stored: last null) only the area in use opens.
// `expandable`: whether the area has pages; the menu hands in what its (possibly made-up) model says, the default reads the model.
export function moved(state, area, expandable = hasPages(area)) {
  if (area == null || area === state.last) return state;
  return { ...state, open: expandable ? withKey(state.open, area) : state.open, last: area };
}

// A click on an area's line: open <-> folded, in place, pinned or not (it never unpins). The menu wires the click on an area
// with pages only.
export function toggled(state, area, _inUse) {
  return { ...state, open: state.open.includes(area) ? without(state.open, area) : withKey(state.open, area) };
}

// The pin control: the place only. `open` is not touched.
export function pinToggled(state, area) {
  return { ...state, pinned: state.pinned.includes(area) ? without(state.pinned, area) : withKey(state.pinned, area) };
}

// --- the store ----------------------------------------------------------------------------------------------------

const keyList = (v) => (Array.isArray(v) ? [...new Set(v.filter((k) => typeof k === 'string' && k !== ''))] : []);
const lastOf = (v) => (typeof v === 'string' && v !== '' ? v : null);

function parseAreas(raw) {
  try {
    const o = JSON.parse(raw);
    if (!o || typeof o !== 'object' || Array.isArray(o) || o.v !== 2) return defaultAreas();
    return { pinned: keyList(o.pinned), open: keyList(o.open), last: lastOf(o.last) };
  } catch {
    return defaultAreas();
  }
}

// Today's build (kaarne.menu.areas.v1: { v:1, pinned, open, folded, last }) drew an area open when it was pinned, or opened by a
// click, or in use (`last`) and not folded. The same set is the hybrid's `open`, so no area that was open or pinned is lost.
function parseLegacyAreas(raw) {
  try {
    const o = JSON.parse(raw);
    if (!o || typeof o !== 'object' || Array.isArray(o) || o.v !== 1) return null;
    const pinned = keyList(o.pinned);
    const folded = keyList(o.folded);
    const last = lastOf(o.last);
    const open = keyList([...pinned, ...keyList(o.open), ...(last && !folded.includes(last) ? [last] : [])]).filter(hasPages);
    return { pinned, open, last };
  } catch {
    return null;
  }
}

function readItem(storage, key) {
  try { return storage.getItem(key); } catch { return null; }
}

// storage = a Storage (getItem / setItem). v2 stored -> read as it is. Nothing under v2 -> today's v1 value is read once and
// the result written under v2 (v1 is never written or removed). Corrupt JSON, another `v` or a storage that throws -> the
// defaults (and nothing is overwritten until the next save).
export function loadAreas(storage = globalThis.localStorage) {
  if (!storage) return defaultAreas();
  const raw = readItem(storage, MENU_AREAS_KEY);
  if (raw != null) return parseAreas(raw);
  const legacy = readItem(storage, LEGACY_AREAS_KEY);
  if (legacy != null) {
    const state = parseLegacyAreas(legacy);
    if (!state) return defaultAreas(); // corrupt or foreign: nothing is written over it
    saveAreas(storage, state);
    return state;
  }
  return defaultAreas();
}

// -> true when written. A storage that throws (full, disabled) just means the state does not persist.
export function saveAreas(storage, state) {
  try {
    storage.setItem(MENU_AREAS_KEY, JSON.stringify({ v: 2, pinned: state.pinned, open: state.open, last: state.last }));
    return true;
  } catch {
    return false;
  }
}
