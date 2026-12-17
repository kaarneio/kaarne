// SPDX-License-Identifier: AGPL-3.0-or-later
// THE VIEW-MODEL of the Needs-you panel: the sections, their counts, the badge,
// the foot line and the filters, as ONE pure function, plus the per-browser choices behind it.
//
//   viewOf(snapshot, prefs) -> { sections, badge, everything, footLine, lanes, kinds, lane, onlyMe }
//
// No DOM, no import of a view or the api (attentionKinds.js and ui/prefs.js only). The rules:
//   - "only what needs me" is ON from the start.
//   - "Tasks started" is quiet from the start.
//   - "Questions an agent rules" is a section of its own; the foot line is how the reader learns it exists.
//
// SNAPSHOT  what attentionStore serves: { needs, look, more }, each a list of NeedsYouItem (attentionKinds.js). Every
//           item carries `section`; an item without one gets sectionOf(item). The three lists are one list here: the section
//           decides where a row goes, not the list it came in. Rows with the same id are one row (the first wins).
//           The idle Ask AI chats (a needs-input item that waits for 'nobody') are folded into ONE item here: kind
//           'ask-ai-chats', id 'ask-ai-chats', section 'updates', n = how many, chats = [{ sessionId, title, at }] newest first
//           (the shape web/views/needsYouCard.js draws).
//
// PREFS     { onlyMe: boolean (default true), lane: 'all' | a lane key (default 'all'),
//             hidden: { [sectionKey]: true }   a kind hidden with its button,
//             quiet:  { [sectionKey]: boolean } the reader's own choice; absent = the section's quietByDefault,
//             folds:  { [sectionKey]: boolean } true = the reader closed it, false = the reader opened it; absent = the default,
//             seen:   { [itemId]: stamp }      rows the reader marked seen }.
//           hidden and seen may also be arrays of keys / ids. Anything else is read as the default. The prefs are plain data;
//           createNeedsYouPrefs() below keeps them per browser (keys kaarne.needsYou.*).
//
// RESULT
//   sections[]  { key, label, short, mark, why, words, rows, groups, count, countText, open, quiet, counted, hiddenWhenOnlyMe }
//               in the drawn order. A section is left out when its kind is hidden, when the lane filter leaves it no row, when
//               it holds no row, or when onlyMe is on and the section is hiddenWhenOnlyMe. rows are newest first.
//               `groups` is [] except for 'updates': [{ key, label, rows, count }] (reported to its lead and idle; reported and
//               working again; a lead that reported; the Ask AI chats, one row). `count` is the number of things the rows stand
//               for (an item's n, else 1); `countText` is "18", or "1 of 6" under a lane filter (what the lane keeps of what
//               there is). `open` is whether the reader sees it unfolded; a quiet section is closed unless the reader opened it.
//   badge       the things that wait for you: sections that are counted, not quiet, not hidden, not left out.
//   everything  the things in every section whose kind is not hidden, onlyMe or not (the "everything" button's number).
//   footLine    while onlyMe is on and kinds are left out of it: "61 more need nothing from you: 1 for an agent to rule · 38
//               session updates · 22 tasks started"; null otherwise.
//   lanes[]     { key, title, count } for the lane select: every lane that has a row (not seen), 'own' included.
//   kinds[]     one entry per section, for the kind buttons of the filter bar, whatever is left out:
//               { key, label, short, mark, count, hidden, quiet }. count = what the lane filter keeps of the kind.
//   lane        the lane filter as applied ('all' when the stored lane no longer has a row), onlyMe the mode as applied.

import { SECTIONS, WAITS_FOR, OWN_LANE, sectionOf } from './attentionKinds.js';
import { pref, seenMap } from './ui/prefs.js';

/** The lane filter value that keeps every row. */
export const ALL_LANES = 'all';

/** Sections the reader sees unfolded when nobody folded or opened them (the drawing's data-open-default). */
export const OPEN_BY_DEFAULT = Object.freeze(['questions', 'sessions', 'messages']);

/** The groups of "Session updates", in the drawn order. */
export const UPDATE_GROUPS = Object.freeze([
  Object.freeze({ key: 'idle', label: 'Reported to its lead, idle' }),
  Object.freeze({ key: 'working', label: 'Reported, working again' }),
  Object.freeze({ key: 'lead', label: 'A lead reported to the Chief' }),
  Object.freeze({ key: 'ask-ai', label: 'Your Ask AI chats' }),
]);

/** localStorage keys (per browser). */
export const PREF_KEYS = Object.freeze({
  onlyMe: 'kaarne.needsYou.onlyMe',
  lane: 'kaarne.needsYou.lane',
  hidden: 'kaarne.needsYou.hidden',
  quiet: 'kaarne.needsYou.quiet',
  folds: 'kaarne.needsYou.folds',
  seen: 'kaarne.needsYou.seen',
});

export const ASK_AI_ID = 'ask-ai-chats';

const SECTION_KEYS = new Set(SECTIONS.map((s) => s.key));

// --- prefs read -----------------------------------------------------------------------------------------------------------------

const isObj = (v) => v !== null && typeof v === 'object' && !Array.isArray(v);

// A set of keys from an array of keys or a { key: truthy } map.
function keySet(v) {
  if (v instanceof Set) return new Set(v);
  if (Array.isArray(v)) return new Set(v.filter((k) => typeof k === 'string'));
  if (isObj(v)) return new Set(Object.keys(v).filter((k) => v[k]));
  return new Set();
}

// A { key: boolean } map; entries that are not booleans are left out (they are no choice).
function boolMap(v) {
  const out = {};
  if (!isObj(v)) return out;
  for (const [k, b] of Object.entries(v)) if (typeof b === 'boolean') out[k] = b;
  return out;
}

/** The prefs as viewOf reads them: every field present and well-formed. */
export function normalizePrefs(prefs) {
  const p = isObj(prefs) ? prefs : {};
  return {
    onlyMe: typeof p.onlyMe === 'boolean' ? p.onlyMe : true,
    lane: typeof p.lane === 'string' && p.lane ? p.lane : ALL_LANES,
    hidden: keySet(p.hidden),
    quiet: boolMap(p.quiet),
    folds: boolMap(p.folds),
    seen: keySet(p.seen),
  };
}

// --- items ----------------------------------------------------------------------------------------------------------------------

const numberOf = (item) => (Number.isFinite(item?.n) && item.n >= 1 ? Math.floor(item.n) : 1);
const stampOf = (item) => { const t = Date.parse(item?.at ?? ''); return Number.isNaN(t) ? -Infinity : t; };
const newestFirst = (a, b) => stampOf(b) - stampOf(a);
const laneKeyOf = (item) => item?.lane?.key ?? OWN_LANE;

// The idle Ask AI chats as ONE item. `chats` newest first; the item is dated by the newest.
function askAiItem(chats) {
  const sorted = chats.slice().sort(newestFirst);
  const n = sorted.length;
  return {
    id: ASK_AI_ID, kind: 'ask-ai-chats', tone: 'info', section: 'updates', waitsFor: WAITS_FOR.nobody,
    title: `${n} Ask AI chat${n === 1 ? '' : 's'}`, fullTitle: `${n} Ask AI chat${n === 1 ? '' : 's'} ${n === 1 ? 'is' : 'are'} idle`,
    who: '', now: 'idle', at: sorted[0]?.at ?? null, lane: { key: OWN_LANE, title: 'your own sessions' }, n,
    chats: sorted.map((c) => ({ sessionId: c.sessionId, title: c.title || '', at: c.at ?? null })),
  };
}

const isAskAiRow = (item) => item?.kind === 'needs-input' && item.waitsFor === WAITS_FOR.nobody;

/**
 * Every row of the snapshot as one list, each with its section: the three lists joined, a repeated id dropped, the idle Ask AI
 * chats folded into one item, an item of a section this file does not know dropped.
 * @returns {object[]}
 */
export function itemsOf(snapshot) {
  const lists = [snapshot?.needs, snapshot?.look, snapshot?.more];
  const seenIds = new Set();
  const items = [];
  const chats = [];
  for (const list of lists) {
    if (!Array.isArray(list)) continue;
    for (const raw of list) {
      if (!raw || raw.id == null || seenIds.has(raw.id)) continue;
      seenIds.add(raw.id);
      if (isAskAiRow(raw)) { chats.push({ sessionId: raw.sessionId, title: raw.title, at: raw.at ?? null, id: raw.id }); continue; }
      const section = raw.section ?? sectionOf(raw);
      if (!SECTION_KEYS.has(section)) continue;
      items.push(raw.section === section ? raw : { ...raw, section });
    }
  }
  if (chats.length) items.push(askAiItem(chats));
  return items;
}

/**
 * Which group of "Session updates" an item stands in.
 *  an Ask AI row                     -> 'ask-ai'
 *  a lead's own report (the item's lane is the session itself, a depth-1 session) -> 'lead'
 *  an agent that reported and works on (a session-update, or a report whose "now" says so) -> 'working'
 *  anything else (idle after its report)  -> 'idle'
 */
export function updateGroupOf(item) {
  if (item?.kind === 'ask-ai-chats') return 'ask-ai';
  if (item?.sessionId && item.lane?.key === item.sessionId) return 'lead';
  if (item?.kind === 'session-update') return 'working';
  if (item?.kind === 'report' && /working again$/.test(String(item.now ?? ''))) return 'working';
  return 'idle';
}

function groupsOf(rows) {
  const out = [];
  for (const g of UPDATE_GROUPS) {
    const own = rows.filter((r) => updateGroupOf(r) === g.key);
    if (own.length) out.push({ key: g.key, label: g.label, rows: own, count: own.reduce((n, r) => n + numberOf(r), 0) });
  }
  return out;
}

// --- the view -------------------------------------------------------------------------------------------------------------------

const sum = (rows) => rows.reduce((n, r) => n + numberOf(r), 0);

/**
 * The panel's view-model. Pure: the same snapshot and prefs give the same result; nothing is read from or written to storage.
 * @param {{needs?: object[], look?: object[], more?: object[]}} snapshot
 * @param {object} [prefs] see the header
 */
export function viewOf(snapshot, prefs) {
  const p = normalizePrefs(prefs);
  const items = itemsOf(snapshot).filter((it) => !p.seen.has(it.id));

  // The lanes the select offers: those with a row, whatever the filter. A stored lane that has none is read as "all".
  const laneMap = new Map();
  for (const it of items) {
    const key = laneKeyOf(it);
    const cur = laneMap.get(key) ?? { key, title: it.lane?.title || key, count: 0 };
    cur.count += numberOf(it);
    laneMap.set(key, cur);
  }
  const lanes = [...laneMap.values()].sort((a, b) => b.count - a.count || a.title.localeCompare(b.title));
  const lane = p.lane !== ALL_LANES && laneMap.has(p.lane) ? p.lane : ALL_LANES;

  const sections = [];
  const kinds = [];
  const leftOut = [];
  let leftOutCount = 0;
  let badge = 0;
  let everything = 0;

  for (const def of SECTIONS) {
    const all = items.filter((it) => it.section === def.key);
    const rows = (lane === ALL_LANES ? all : all.filter((it) => laneKeyOf(it) === lane)).sort(newestFirst);
    const count = sum(rows);
    const total = sum(all);
    const hidden = p.hidden.has(def.key);
    const quiet = typeof p.quiet[def.key] === 'boolean' ? p.quiet[def.key] : !!def.quietByDefault;
    kinds.push({ key: def.key, label: def.label, short: def.short, mark: def.mark, count, hidden, quiet });
    if (hidden) continue;
    everything += count;
    if (count === 0) continue;

    if (p.onlyMe && def.hiddenWhenOnlyMe) { leftOut.push(`${count} ${def.words}`); leftOutCount += count; continue; }

    const fold = p.folds[def.key];
    const open = fold === true ? false : fold === false ? true : !quiet && OPEN_BY_DEFAULT.includes(def.key);
    if (def.counted && !quiet) badge += count;
    sections.push({
      key: def.key, label: def.label, short: def.short, mark: def.mark, why: def.why, words: def.words,
      counted: def.counted, hiddenWhenOnlyMe: def.hiddenWhenOnlyMe,
      rows, groups: def.key === 'updates' ? groupsOf(rows) : [],
      count, countText: lane === ALL_LANES ? String(count) : `${count} of ${total}`,
      open, quiet,
    });
  }

  const footLine = leftOutCount > 0 ? `${leftOutCount} more need nothing from you: ${leftOut.join(' · ')}` : null;

  return { sections, badge, everything, footLine, lanes, kinds, lane, onlyMe: p.onlyMe };
}

// --- the choices, kept per browser ----------------------------------------------------------------------------------------------

// A section's quiet flag as the reader sees it now (his choice, else the section's default).
const quietNow = (prefs, key) => {
  if (typeof prefs.quiet[key] === 'boolean') return prefs.quiet[key];
  return !!SECTIONS.find((s) => s.key === key)?.quietByDefault;
};

function readJson(raw, fallback) {
  if (raw == null || raw === '') return fallback;
  try { return JSON.parse(raw); } catch { return fallback; }
}

// Whoever draws the list tells the others when the reader changed a choice, so the rail's panel and the Overview's section, two lists
// of one page, follow one another at once. One set for the module: every createNeedsYouPrefs() instance writes the same keys.
const prefListeners = new Set();

/** Calls fn() after any needs-you choice is written by this page (any instance). Returns the function that stops it. */
export function onPrefsChange(fn) {
  prefListeners.add(fn);
  return () => { prefListeners.delete(fn); };
}

function prefsChanged() {
  for (const fn of [...prefListeners]) {
    try { fn(); } catch { /* a listener's failure must not undo the reader's choice */ }
  }
}

/**
 * The reader's choices, kept in this browser's localStorage on the ui/prefs.js helpers (keys PREF_KEYS). load() returns the
 * prefs viewOf reads; every setter writes one key and returns nothing. Storage that is missing or refuses is the default:
 * nothing here throws.
 */
export function createNeedsYouPrefs() {
  const onlyMe = pref(PREF_KEYS.onlyMe);
  const lane = pref(PREF_KEYS.lane);
  const hidden = pref(PREF_KEYS.hidden);
  const quiet = pref(PREF_KEYS.quiet);
  const folds = pref(PREF_KEYS.folds);
  const seen = seenMap(PREF_KEYS.seen);

  const guard = (fn, fallback) => { try { return fn(); } catch { return fallback; } };

  function load() {
    return guard(() => ({
      onlyMe: onlyMe.get() !== '0',
      lane: lane.get() || ALL_LANES,
      hidden: readJson(hidden.get(), []),
      quiet: readJson(quiet.get(), {}),
      folds: readJson(folds.get(), {}),
      seen: seen.load(),
    }), normalizePrefs(null));
  }
  const write = (store, value) => guard(() => store.set(value), undefined);
  const known = (key) => SECTION_KEYS.has(key);

  const prefs = {
    load,
    setOnlyMe(on) { write(onlyMe, on ? '1' : '0'); },
    setLane(key) { write(lane, !key || key === ALL_LANES ? null : String(key)); },
    toggleHidden(key) {
      if (!known(key)) return;
      const cur = keySet(readJson(guard(() => hidden.get(), null), []));
      if (cur.has(key)) cur.delete(key); else cur.add(key);
      write(hidden, cur.size ? JSON.stringify([...cur]) : null);
    },
    // Toggles the section's quiet flag. A fold the reader made before is dropped (a section quieted closes, one made loud
    // goes back to its default), as the drawing does.
    toggleQuiet(key) {
      if (!known(key)) return;
      const current = normalizePrefs(load());
      const next = { ...current.quiet, [key]: !quietNow(current, key) };
      write(quiet, JSON.stringify(next));
      const f = { ...current.folds };
      delete f[key];
      write(folds, Object.keys(f).length ? JSON.stringify(f) : null);
    },
    // open === true: the reader opened it; false: the reader closed it.
    setFold(key, open) {
      if (!known(key)) return;
      const current = normalizePrefs(load());
      write(folds, JSON.stringify({ ...current.folds, [key]: !open }));
    },
    markSeen(id, stamp = new Date().toISOString()) {
      if (id == null || id === '') return;
      guard(() => seen.markSeen(String(id), stamp), undefined);
    },
  };
  // Every setter tells the listeners (onPrefsChange) once it has written; load() is a read.
  for (const name of Object.keys(prefs)) {
    if (name === 'load') continue;
    const set = prefs[name];
    prefs[name] = (...args) => { set(...args); prefsChanged(); };
  }
  return prefs;
}
