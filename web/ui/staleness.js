// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/staleness.js — staleItems(), the client-local snooze helpers and the
// per-person threshold pref behind the "Going stale" card.
// Pure: no DOM, no fetch — the caller hands it the rows it
// already has (GET /api/work/tasks | plans | questions) and gets back what
// has gone quiet, so it is testable under plain node.
//
// HARD RULE: this is a dashboard-only surface for humans. Nothing here
// is, or may be, wired into session(digest)/recall or the nudge tool — agents
// must not be sidetracked by it. No C++ side exists, by design.
//
// Kit-only: imports only prefs.js (and re-exports the pure stalePrompt template below).

import { numberPref, readKey, writeKey, removeKey } from './prefs.js';

export const DEFAULT_STALE_DAYS = 14; // per-person pref, default 14 days
export const SNOOZE_DAYS = 7;         // client-local snooze, 7 days
export const SNOOZE_KEY = 'kaarne.stale.snoozed';
const DAY_MS = 86400000;

// Per-person threshold (Settings -> Me): a localStorage preference, not a
// secret — the same tier as the theme and the panel layouts.
export const staleDaysPref = numberPref('kaarne.stale.days', DEFAULT_STALE_DAYS, { min: 1, max: 365 });

// "Open" per entity, from the task's own ruling: tasks pending /
// in_progress / blocked, plans draft / active, questions open.
const OPEN = {
  task: new Set(['pending', 'in_progress', 'blocked']),
  plan: new Set(['draft', 'active']),
  question: new Set(['open']),
};

// Server stamps are ISO ("2026-08-12T11:30:00Z"); the notes use "YYYY-MM-DD
// HH:MM:SS" (UTC, no zone). Anything unreadable is NaN, and an item with an
// unreadable stamp is skipped rather than guessed at.
export function stampMs(value) {
  if (typeof value === 'number') return value;
  if (value == null) return NaN;
  let s = String(value).trim();
  if (/^\d{4}-\d{2}-\d{2} \d/.test(s)) s = s.replace(' ', 'T');
  if (/T/.test(s) && !/(Z|[+-]\d{2}:?\d{2})$/i.test(s)) s += 'Z';
  return Date.parse(s);
}

function nowMs(now) {
  if (now == null) return Date.now();
  if (now instanceof Date) return now.getTime();
  return stampMs(now);
}

const enc = encodeURIComponent;

function hrefFor(kind, row) {
  if (kind === 'plan') return `#/work/plans/${enc(row.plan_id)}`;
  // A task or question lives inside its plan's page; a loose one (no plan) has
  // only its list page (boardAttention.js / boardLanes.js do the same).
  if (row.plan_id) return `#/work/plans/${enc(row.plan_id)}`;
  return kind === 'task' ? '#/work/tasks' : '#/work/questions';
}

// Whether a row is still "open" for its kind — the one definition shared by
// staleItems() and the in-place age chip (ui/chips.js ageChip), so a finished
// item never looks alarming anywhere.
export function isOpenItem(kind, status) {
  return OPEN[kind]?.has(status) ?? false;
}

// Whole days since `stamp` (floored, never negative); NaN for no/unreadable stamp.
export function ageDaysOf(stamp, now = null) {
  const age = nowMs(now) - stampMs(stamp);
  return Number.isNaN(age) ? NaN : Math.max(0, Math.floor(age / DAY_MS));
}

const ID_FIELD = { task: 'task_id', plan: 'plan_id', question: 'question_id' };

// staleItems({tasks, plans, questions}, {days, now}) -> the open items whose
// updated_at is OLDER than `days` (strictly: exactly N days old is not yet
// stale), oldest first, each {kind, id, title, workspace, ageDays, href}.
export function staleItems({ tasks = [], plans = [], questions = [] } = {}, { days = DEFAULT_STALE_DAYS, now = null } = {}) {
  const nowAt = nowMs(now);
  const limit = days * DAY_MS;
  const out = [];
  const take = (kind, rows) => {
    for (const row of rows ?? []) {
      if (!isOpenItem(kind, row.status)) continue;
      const age = nowAt - stampMs(row.updated_at);
      if (!(age > limit)) continue; // also drops NaN (no / unreadable stamp)
      out.push({
        age,
        item: {
          kind,
          id: String(row[ID_FIELD[kind]]),
          title: row.title ?? '',
          workspace: row.workspace_id ?? row.workspace ?? '',
          ageDays: Math.floor(age / DAY_MS),
          href: hrefFor(kind, row),
        },
      });
    }
  };
  take('task', tasks);
  take('plan', plans);
  take('question', questions);
  out.sort((a, b) => b.age - a.age || a.item.kind.localeCompare(b.item.kind) || a.item.id.localeCompare(b.item.id));
  return out.map((o) => o.item);
}

// The triage question the "Going stale" card's Ask AI hands to the rail chat now lives with every
// other Ask AI template (views/askAiTemplates.js, - pure, imports nothing); re-exported so the
// name and its callers stay. The caller puts the item's mention token in front. It asks the AI to PROPOSE; the
// human says "close it" - nothing here closes anything.
export { stalePrompt } from '../views/askAiTemplates.js';

// The age chip's tone escalates with how far past the threshold the item is:
// neutral until 2x, warning from 2x, critical from 4x.
export function staleTone(ageDays, days) {
  if (ageDays >= days * 4) return 'critical';
  if (ageDays >= days * 2) return 'warning';
  return 'neutral';
}

// --- snooze --------------------------------------------------------------------
//
// Client-local, never sent anywhere. Same idea as the seen-map
// (prefs.js seenMap(): one localStorage JSON map keyed by id), but the stamp
// is the moment the snooze ENDS. The storage and the clock are injected, so
// the helpers are pure and testable; the card passes localStorage and the real
// clock.

function snoozeKey(item) { return `${item.kind}:${item.id}`; }

function loadSnoozes(storage) {
  try {
    const parsed = JSON.parse(readKey(SNOOZE_KEY, { storage }) ?? '{}');
    return parsed && typeof parsed === 'object' && !Array.isArray(parsed) ? parsed : {};
  } catch { return {}; }
}

function saveSnoozes(storage, map) {
  try {
    if (Object.keys(map).length) writeKey(SNOOZE_KEY, JSON.stringify(map), { storage });
    else removeKey(SNOOZE_KEY, { storage });
  } catch { /* storage full/disabled -- the snooze just does not stick */ }
}

export function isSnoozed(storage, item, now = Date.now()) {
  const until = Number(loadSnoozes(storage)[snoozeKey(item)]);
  return Number.isFinite(until) && until > nowMs(now);
}

// Snooze `item` for SNOOZE_DAYS from `now`; entries that have already expired
// are dropped on the same write so the map never grows without bound.
export function snoozeItem(storage, item, now = Date.now(), days = SNOOZE_DAYS) {
  const at = nowMs(now);
  const map = loadSnoozes(storage);
  for (const [key, until] of Object.entries(map)) if (!(Number(until) > at)) delete map[key];
  map[snoozeKey(item)] = at + days * DAY_MS;
  saveSnoozes(storage, map);
}

export function clearSnoozes(storage) {
  try { removeKey(SNOOZE_KEY, { storage }); } catch { /* nothing to clear */ }
}
