// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/selectMode.js — the pure half of the
// Sessions page's Select mode — choosing agent sessions by rule, predicting which of
// the chosen rows a delete must SKIP, running the deletes in a bounded batch and
// wording the one result. No DOM and no fetch: views/sessions.js draws it and hands
// in the requests, the node tests (selectMode.test.mjs) drive it directly.
//
// RULE CHIPS. A chip is a predicate over one /api/agent-sessions row. Active chips
// are ANDed and REPLACE the selection: turning a chip on or off re-ticks exactly the
// rows that match every active chip (no chip active = nothing ticked by rule). A
// union was rejected on purpose: for a destructive action "Stale + role Verifier"
// must mean the stale Verifiers, not every stale row plus every Verifier. Ticks and
// unticks made by hand after that are kept until the next chip change or Clear.
//
//   stale     ★ the daemon's own verdict on the row (stale: true): exited|killed,
//             closed >= session_reap_after_hours ago, no held branch, no live
//             process / successor / descendant
//   finished  status exited | killed
//   older     closed at least N hours ago (24 or 168); a row with no closedAt
//             (still running) never matches
//   plan      the plan the session was launched for: origin plan id, or the plan of
//             its origin task (origin.planId)
//   role      the session's role
//   lineage   every iteration of one rotation lineage (lineageId)
//
// SKIPS. Nothing is ever force-deleted (`force` is never sent). The per-id DELETE route
// itself refuses a running row and a row whose worktree holds unmerged commits (409,
// error.reason "running" | "heldBranch"), as well as a row with RUNNING
// descendants (409) — so a prediction that is wrong, or stale, costs a skip, never a
// kill. The page still predicts every skip here from the fields it has loaded (so the
// confirm dialog can name them), re-checks each row (a fresh GET) right before its
// DELETE, and turns a server 409 into a skip carrying the server's reason
// (deleteErrorOutcome):
//
//   live-process     the row is running (or the daemon's registry still holds it)
//   live-successor   it rotated into a successor that is running
//   live-descendant  a session below it (spawned by it, any depth) is running
//   held-worktree    its worktree holds unmerged commits (the stale scan's
//                    excludedIds.heldBranch — exact, but only for rows past the
//                    stale threshold)
//   worktree-unconfirmed  the worktrees listing says clean: false — uncommitted
//                    changes or commits past the session's base. That listing cannot
//                    tell merged from unmerged, so it over-reports on purpose: a row
//                    the daemon already calls stale is never skipped for it (the stale
//                    rule checked the branch), any other row is
//
// BATCH. runBatch() deletes with a small concurrency (default 3), deepest rows first
// (a worker before its lead), reports progress after each row, and returns one
// outcome per id — deleted | skipped | failed — with the reason. batchSummary()
// turns those into the one result notice.
//
// THE CONTROLLER. createSelectMode() is the stateful
// half both hosts share — the Sessions page's Agent sessions panel (views/sessions.js) and the
// Orchestrator's Cockpit tree (views/orchestratorBoard.js): the select state (on/off, ticks,
// anchor, chips, busy), the chip bar, the sticky action strip, the row checkbox (click + shift
// range), the confirm body, delete-one-with-recheck and the batch with its one notice. A host
// hands in only WHICH rows (rows / known / orderedIds), HOW to repaint (redraw) and what to do
// once rows are gone (afterBatch); it places the chip bar, the strip and each row's checkbox
// where its own layout wants them. Nothing here knows a table or a tree.
//
// LIFECYCLE. enter() adds ONE document 'keydown' listener (Esc leaves);
// leave() and detach() remove it. The HOST owns the controller's lifetime: whenever its DOM leaves the document it
// calls detach() — the Sessions panel from its panel unmount (panels.js unmountBody: a collapse, or the router's
// teardown app.js swapLiveView -> mountPage -> page.destroy -> host.destroy), the Orchestrator board from its view
// teardown. Without that, navigating away while selecting left the listener on the document, and the first Escape
// on an unrelated page was swallowed (preventDefault) and repainted the detached list.
// A host may also pass isLive() (false while its view is mounted but not shown — a pinned tab tabs.js hid); Escape
// is then not this controller's to take.

import { api, ApiError, friendlyMessage } from '../api.js';
import { el } from '../dom.js';
import { confirm } from './dialog.js';
import { notify } from './notices.js';

export const FINISHED_STATUSES = new Set(['exited', 'killed']);
export const OLDER_THAN_CHOICES = [24, 168];
export const DEFAULT_CONCURRENCY = 3;

export const SKIP_TEXT = {
  'live-process': 'still running',
  'live-successor': 'its successor is running',
  'live-descendant': 'a session below it is running',
  'held-worktree': 'its worktree holds unmerged commits',
  'worktree-unconfirmed': 'its worktree has commits or changes not yet confirmed merged',
  'worktree-unknown': 'its worktree could not be checked',
  gone: 'already gone',
};

/**
 * True when `node` is in the document and no ancestor is [hidden] — a host's isLive() for createSelectMode. tabs.js
 * hides an inactive pinned tab only by setting `hidden` on its node, so a view there stays connected but is not shown.
 */
export function shownInDocument(node) {
  if (!node || node.isConnected === false) return false;
  for (let n = node; n; n = n.parentNode) if (n.hidden === true) return false;
  return true;
}

const parentOf = (row) => row?.spawnedBySessionId ?? row?.parentSessionId ?? null;

/** Hours since the row closed, or null when it has not (or the stamp is unreadable). */
export function closedHoursAgo(row, now = Date.now()) {
  if (!row?.closedAt) return null;
  const t = Date.parse(row.closedAt);
  if (!Number.isFinite(t)) return null;
  return Math.max(0, (now - t) / 3600000);
}

/** The plan a session was launched for (origin plan, or the plan of its origin task). */
export function planOf(row) {
  const o = row?.origin;
  if (!o) return null;
  if (o.kind === 'plan') return o.id ?? null;
  return o.planId ?? null;
}

/** An empty chip set: nothing active. */
export function noRules() {
  return { stale: false, finished: false, olderThanHours: null, plan: null, role: null, lineage: null };
}

export function anyRuleActive(rules) {
  const r = rules ?? {};
  return Boolean(r.stale || r.finished || r.olderThanHours || r.plan || r.role || r.lineage);
}

/** Does one row satisfy EVERY active chip? (false when no chip is active) */
export function matchesRules(row, rules, now = Date.now()) {
  const r = rules ?? {};
  if (!anyRuleActive(r)) return false;
  if (r.stale && row?.stale !== true) return false;
  if (r.finished && !FINISHED_STATUSES.has(row?.status)) return false;
  if (r.olderThanHours) {
    const h = closedHoursAgo(row, now);
    if (h == null || h < r.olderThanHours) return false;
  }
  if (r.plan && planOf(row) !== r.plan) return false;
  if (r.role && row?.role !== r.role) return false;
  if (r.lineage && row?.lineageId !== r.lineage) return false;
  return true;
}

/** The ids the active chips tick, in row order. */
export function selectByRules(rows, rules, now = Date.now()) {
  return (Array.isArray(rows) ? rows : []).filter((row) => matchesRules(row, rules, now)).map((row) => row.sessionId);
}

/**
 * The choices the By plan / By role / Lineage chips offer, from the rows on screen,
 * each with how many rows it covers. Plans carry the origin's title when one is
 * known; a lineage is labelled by its newest iteration's title.
 */
export function chipChoices(rows) {
  const list = Array.isArray(rows) ? rows : [];
  const plans = new Map();
  const roles = new Map();
  const lineages = new Map();
  for (const row of list) {
    const plan = planOf(row);
    if (plan) {
      const entry = plans.get(plan) ?? { id: plan, label: null, count: 0 };
      entry.count += 1;
      if (!entry.label && row.origin?.kind === 'plan' && row.origin.title) entry.label = row.origin.title;
      plans.set(plan, entry);
    }
    if (row.role) roles.set(row.role, (roles.get(row.role) ?? 0) + 1);
    if (row.lineageId) {
      const entry = lineages.get(row.lineageId) ?? { id: row.lineageId, label: null, iteration: -1, count: 0 };
      entry.count += 1;
      const it = row.rotationIteration ?? 0;
      if (it >= entry.iteration) { entry.iteration = it; entry.label = row.title || row.sessionId; }
      lineages.set(row.lineageId, entry);
    }
  }
  const byLabel = (a, b) => String(a.label).localeCompare(String(b.label));
  return {
    plans: [...plans.values()].map((p) => ({ id: p.id, label: p.label || p.id, count: p.count })).sort(byLabel),
    roles: [...roles.entries()].map(([role, count]) => ({ id: role, label: role, count })).sort(byLabel),
    // A lineage of one row is no choice worth offering.
    lineages: [...lineages.values()].filter((l) => l.count > 1).map((l) => ({ id: l.id, label: l.label, count: l.count })).sort(byLabel),
  };
}

/** The ids from `anchorId` to `targetId` inclusive, in `orderedIds` order ([] if either is not there). */
export function rangeBetween(orderedIds, anchorId, targetId) {
  const ids = Array.isArray(orderedIds) ? orderedIds : [];
  const a = ids.indexOf(anchorId);
  const b = ids.indexOf(targetId);
  if (a === -1 || b === -1) return [];
  const [lo, hi] = a <= b ? [a, b] : [b, a];
  return ids.slice(lo, hi + 1);
}

/**
 * One checkbox click. A plain click toggles the row and makes it the anchor; a
 * shift-click with an anchor sets every row between the anchor and this one to
 * `checked` (the state the clicked box now shows) and keeps the anchor.
 * Returns { selected: Set, anchor }. The input set is not mutated.
 */
export function applyClick({ selected, orderedIds, anchor = null, id, checked, shift = false }) {
  const next = new Set(selected ?? []);
  const span = shift && anchor ? rangeBetween(orderedIds, anchor, id) : [];
  const ids = span.length ? span : [id];
  for (const x of ids) { if (checked) next.add(x); else next.delete(x); }
  return { selected: next, anchor: span.length ? anchor : id };
}

/**
 * Why each row must be skipped by a delete, predicted from loaded fields.
 *   rows       every /api/agent-sessions row known (ALL workspaces: a descendant
 *              may sit in another one)
 *   staleScan  GET /api/agent-sessions/stale's answer (excludedIds), or null
 *   worktrees  GET /api/agent-sessions/worktrees's answer ({ worktrees: [...] }),
 *              or null when it could not be loaded
 * Returns Map<sessionId, { code, text, detail? }> — only rows that must be skipped.
 * A row the daemon itself calls stale is never held (its rule already checked the
 * branch). When neither held-worktree source answered, a non-stale finished row
 * that has a working dir is skipped as 'worktree-unknown' rather than guessed.
 */
export function predictSkips(rows, { staleScan = null, worktrees = null } = {}) {
  const list = Array.isArray(rows) ? rows : [];
  const byId = new Map(list.map((r) => [r.sessionId, r]));
  const childrenOf = new Map();
  for (const r of list) {
    const p = parentOf(r);
    if (!p) continue;
    if (!childrenOf.has(p)) childrenOf.set(p, []);
    childrenOf.get(p).push(r.sessionId);
  }
  const excluded = staleScan?.excludedIds ?? {};
  const idSet = (key) => new Set(Array.isArray(excluded[key]) ? excluded[key] : []);
  const heldBranch = idSet('heldBranch');
  const liveProcess = idSet('liveProcess');
  const liveSuccessor = idSet('liveSuccessor');
  const liveDescendant = idSet('liveDescendant');
  const worktreeList = Array.isArray(worktrees?.worktrees) ? worktrees.worktrees : null;
  const dirty = new Set((worktreeList ?? []).filter((w) => w && w.clean === false).map((w) => w.sessionId));
  const heldKnown = Boolean(staleScan) || Boolean(worktreeList);

  const runningBelow = (id) => {
    const out = [];
    const seen = new Set([id]);
    const stack = [...(childrenOf.get(id) ?? [])];
    while (stack.length) {
      const c = stack.pop();
      if (seen.has(c)) continue;
      seen.add(c);
      if (byId.get(c)?.status === 'running') out.push(c);
      stack.push(...(childrenOf.get(c) ?? []));
    }
    return out;
  };

  const skips = new Map();
  for (const r of list) {
    const id = r.sessionId;
    const put = (code, detail) => skips.set(id, { code, text: SKIP_TEXT[code], ...(detail ? { detail } : {}) });
    if (r.status === 'running' || liveProcess.has(id)) { put('live-process'); continue; }
    const successor = r.rotatedToSessionId ? byId.get(r.rotatedToSessionId) : null;
    if ((successor && successor.status === 'running') || liveSuccessor.has(id)) { put('live-successor'); continue; }
    const below = runningBelow(id);
    if (below.length || liveDescendant.has(id)) {
      put('live-descendant', below.length ? `${below.length} running: ${below.join(', ')}` : null);
      continue;
    }
    if (r.stale === true) continue;
    if (heldBranch.has(id)) { put('held-worktree'); continue; }
    if (dirty.has(id)) { put('worktree-unconfirmed'); continue; }
    if (!heldKnown && r.workingDir) put('worktree-unknown');
  }
  return skips;
}

/** How deep a row sits under its leads (0 = no lead among `rows`). */
function depthOf(row, byId) {
  let depth = 0;
  const seen = new Set([row.sessionId]);
  for (let p = byId.get(parentOf(row)); p && !seen.has(p.sessionId); p = byId.get(parentOf(p))) {
    seen.add(p.sessionId);
    depth += 1;
  }
  return depth;
}

/**
 * Split a selection into what the batch deletes and what it skips.
 * Returns { toDelete: [row], skipped: [{ row, code, text, detail? }] }:
 * toDelete deepest first (a worker before its lead), then oldest iteration first;
 * skipped in row order.
 */
export function planBatch(selectedIds, rows, skips) {
  const list = Array.isArray(rows) ? rows : [];
  const byId = new Map(list.map((r) => [r.sessionId, r]));
  const chosen = list.filter((r) => selectedIds?.has?.(r.sessionId));
  const skipped = [];
  const toDelete = [];
  for (const row of chosen) {
    const why = skips?.get?.(row.sessionId);
    if (why) skipped.push({ row, ...why });
    else toDelete.push(row);
  }
  const depth = new Map(toDelete.map((r) => [r.sessionId, depthOf(r, byId)]));
  toDelete.sort((a, b) => (depth.get(b.sessionId) - depth.get(a.sessionId))
    || ((a.rotationIteration ?? 0) - (b.rotationIteration ?? 0)));
  return { toDelete, skipped };
}

/**
 * Run `deleteOne(id)` over `ids` with at most `concurrency` in flight. deleteOne
 * resolves { outcome: 'deleted' | 'skipped' | 'failed', reason? } (a throw counts
 * as failed with its message). onProgress({ done, total, last }) after each id.
 * Resolves the outcomes in `ids` order.
 */
export async function runBatch(ids, deleteOne, { concurrency = DEFAULT_CONCURRENCY, onProgress = null } = {}) {
  const list = Array.isArray(ids) ? ids : [];
  const results = new Array(list.length);
  const width = Math.max(1, Math.min(Number(concurrency) || DEFAULT_CONCURRENCY, list.length || 1));
  let next = 0;
  let done = 0;
  async function lane() {
    while (next < list.length) {
      const i = next++;
      const id = list[i];
      let out;
      try {
        const r = await deleteOne(id);
        out = { id, outcome: r?.outcome ?? 'deleted', ...(r?.reason ? { reason: r.reason } : {}) };
      } catch (e) {
        out = { id, outcome: 'failed', reason: e?.message || String(e) };
      }
      results[i] = out;
      done += 1;
      try { onProgress?.({ done, total: list.length, last: out }); } catch { /* progress is decoration */ }
    }
  }
  await Promise.all(Array.from({ length: width }, lane));
  return results;
}

const plural = (n, word) => `${n} ${word}${n === 1 ? '' : 's'}`;

/**
 * The one result notice. `results` from runBatch, `preSkipped` the planBatch skips
 * (rows never sent). `labelOf(id)` names a row. Returns { text, variant, duration }:
 * success when everything sent was deleted and nothing skipped, warning when rows
 * were skipped, error (sticky) when any delete failed.
 */
export function batchSummary(results, preSkipped = [], labelOf = (id) => id) {
  const out = Array.isArray(results) ? results : [];
  const deleted = out.filter((r) => r.outcome === 'deleted');
  const skipped = [
    ...(Array.isArray(preSkipped) ? preSkipped : []).map((s) => ({ id: s.row?.sessionId ?? s.id, reason: s.text ?? s.reason })),
    ...out.filter((r) => r.outcome === 'skipped'),
  ];
  const failed = out.filter((r) => r.outcome === 'failed');
  const parts = [`Deleted ${plural(deleted.length, 'session')}`];
  if (skipped.length) parts.push(`skipped ${skipped.length}`);
  if (failed.length) parts.push(`failed ${failed.length}`);
  const why = (items) => items.map((r) => `${labelOf(r.id)} — ${r.reason ?? 'no reason given'}`).join('; ');
  let text = `${parts.join(' · ')}.`;
  if (failed.length) text += ` Failed: ${why(failed)}.`;
  if (skipped.length) text += ` Skipped: ${why(skipped)}.`;
  const variant = failed.length ? 'error' : skipped.length ? 'warning' : 'success';
  return { text, variant, duration: failed.length ? 0 : skipped.length ? 12000 : 6000, deleted: deleted.length, skipped: skipped.length, failed: failed.length };
}

/** A fresh row read just before its DELETE: the skip it now needs, or null. */
export function recheckRow(fresh) {
  if (!fresh) return { code: 'gone', text: SKIP_TEXT.gone };
  if (fresh.status === 'running') return { code: 'live-process', text: SKIP_TEXT['live-process'] };
  return null;
}

// What the server's own refusal reasons (error.reason on a 409) mean, for a 409 that
// somehow carries no message.
export const SERVER_REFUSAL_TEXT = {
  running: SKIP_TEXT['live-process'],
  heldBranch: SKIP_TEXT['held-worktree'],
};

/**
 * One DELETE that threw, as a batch outcome. `message` is the server-authored text
 * (friendlyMessage(e)). 404 = already gone and 409 = the server refused this row (running,
 * held worktree, running descendant): both are skips — the row stays — and the 409's
 * reason is the server's own words. Anything else is a failure.
 */
export function deleteErrorOutcome(e, message) {
  if (e?.status === 404) return { outcome: 'skipped', reason: SKIP_TEXT.gone };
  if (e?.status === 409) {
    return { outcome: 'skipped', reason: message || SERVER_REFUSAL_TEXT[e?.reason] || 'refused by the server' };
  }
  return { outcome: 'failed', reason: message };
}

// --- the controller (shared by the Sessions page and the Orchestrator tree) -------------------

export const STALE_SCAN_PATH = '/api/agent-sessions/stale';
export const WORKTREES_PATH = '/api/agent-sessions/worktrees';
export const PROGRESS_NOTICE_ID = 'session-maintenance-batch';
export const CONFIRM_LIST_MAX = 12;
export const sessionPath = (id) => `/api/agent-sessions/${encodeURIComponent(id)}`;

export const labelOf = (row) => row?.title || row?.sessionId || '?';

/** The confirm dialog's body: what goes, and every selected row that stays and why. */
export function deleteConfirmBody(toDelete, skipped) {
  const items = (rows, text) => {
    const shown = rows.slice(0, CONFIRM_LIST_MAX).map((r) => el('li', {}, text(r)));
    if (rows.length > CONFIRM_LIST_MAX) shown.push(el('li', { class: 'muted' }, `… and ${rows.length - CONFIRM_LIST_MAX} more`));
    return shown;
  };
  return el('div', { class: 'sm-confirm' },
    el('p', {}, `This permanently removes ${plural(toDelete.length, 'session')} and ${toDelete.length === 1 ? 'its transcript' : 'their transcripts'}. `
      + 'A worktree that still holds work is kept on disk. Nothing is force-deleted: a row that starts running before its turn is skipped.'),
    el('ul', { class: 'sm-confirm-list sm-confirm-delete' },
      items(toDelete, (r) => `${labelOf(r)}${r.role ? ` (${r.role})` : ''}`)),
    skipped.length ? el('p', { class: 'sm-confirm-skipped-label' }, `Skipped — ${skipped.length} selected row${skipped.length === 1 ? '' : 's'} will stay:`) : null,
    skipped.length ? el('ul', { class: 'sm-confirm-list sm-confirm-skipped' },
      items(skipped, (s) => el('span', {}, el('strong', {}, labelOf(s.row)), ` — ${s.text}${s.detail ? ` (${s.detail})` : ''}`))) : null);
}

/**
 * @param {object} host
 *   rows()        the rows the chips tick and the boxes act on, in scope (the host's own filter applied)
 *   known()       every row known, ALL workspaces (skip prediction: a descendant may sit elsewhere; batch order)
 *   orderedIds()  the ids in the order drawn (shift-click ranges); default rows() order
 *   redraw()      repaint the host (called after every state change)
 *   afterBatch({ deleted:Set })  rows are gone: drop them from the host's list and reload (awaited)
 *   onTicks(selected:Set)  optional: the ticks changed (the tree opens the chains that hold a ticked iteration)
 *   deps          { confirm, notify, now } — the tests swap the dialog, the notices and the clock
 */
export function createSelectMode(host) {
  const ask = host.deps?.confirm ?? confirm;
  const tell = host.deps?.notify ?? notify;
  const now = host.deps?.now ?? (() => Date.now());
  const listRows = () => host.rows() ?? [];
  const knownRows = () => host.known?.() ?? listRows();
  const orderedIds = () => host.orderedIds?.() ?? listRows().map((r) => r.sessionId);

  let selecting = false;
  let selected = new Set();
  let anchor = null;
  let rules = noRules();
  let busy = false;
  let skipInputs = null; // { staleScan, worktrees, note } once Select mode has loaded them
  let confirming = false; // the delete confirm is open: its own Escape closes it, not Select mode

  const changed = () => { host.onTicks?.(selected); };
  const skips = () => predictSkips(knownRows(), skipInputs ?? {});

  // The two held-worktree sources. Either may fail; predictSkips is told which answered.
  async function loadSkipInputs() {
    const [stale, trees] = await Promise.allSettled([
      api.get(STALE_SCAN_PATH, { fresh: true }),
      api.get(WORKTREES_PATH, { fresh: true }),
    ]);
    const staleScan = stale.status === 'fulfilled' ? stale.value : null;
    const worktrees = trees.status === 'fulfilled' ? trees.value : null;
    const note = !staleScan && !worktrees
      ? 'Worktree state could not be checked: rows with a working directory that are not stale are kept.'
      : null;
    skipInputs = { staleScan, worktrees, note };
  }

  /** Drop ticks (and the anchor) of rows that are no longer there. */
  function prune(presentIds) {
    const present = presentIds instanceof Set ? presentIds : new Set(presentIds);
    if ([...selected].some((id) => !present.has(id))) selected = new Set([...selected].filter((id) => present.has(id)));
    if (anchor && !present.has(anchor)) anchor = null;
  }

  function setRules(patch) {
    rules = { ...rules, ...patch };
    selected = new Set(selectByRules(listRows(), rules, now()));
    anchor = null;
    changed();
    host.redraw();
  }

  function clear() {
    rules = noRules();
    selected = new Set();
    anchor = null;
    changed();
    host.redraw();
  }

  async function enter() {
    selecting = true;
    listenEscape(true);
    host.redraw();
    if (!skipInputs) {
      await loadSkipInputs();
      if (selecting) host.redraw(); // left (Esc/Done: already repainted) or detached meanwhile: nothing to draw
    }
  }

  function leave() {
    selecting = false;
    listenEscape(false);
    clear();
  }

  /**
   * The host's DOM is leaving the document (page teardown, panel collapse): drop Select mode and its document
   * listener WITHOUT repainting. Idempotent; the controller stays usable (a re-mounted panel enters again). A batch
   * already running finishes on its own (the delete batch is not this function's to stop).
   */
  function detach() {
    selecting = false;
    listenEscape(false);
    rules = noRules();
    selected = new Set();
    anchor = null;
  }

  /**
   * Escape leaves Select mode (the way out that does not depend on scrolling to the strip). It is ignored while a
   * batch runs (the strip's Done is disabled then too), while the delete confirm is open (its own Escape closes it),
   * and in a text field or a menu (they keep their own Escape). A row checkbox still counts as the page.
   */
  function onKeydown(ev) {
    if (!selecting || busy || confirming || ev?.defaultPrevented) return;
    if (host.isLive && !host.isLive()) return; // mounted but not shown (a hidden pinned tab): not ours
    if (ev.key !== 'Escape' && ev.key !== 'Esc') return;
    const target = ev.target ?? null;
    const tag = String(target?.tagName ?? '').toUpperCase();
    if (tag === 'TEXTAREA' || tag === 'SELECT' || target?.isContentEditable) return;
    if (tag === 'INPUT' && String(target.type ?? '').toLowerCase() !== 'checkbox') return;
    if (typeof document !== 'undefined' && document.querySelector?.('.ui-confirm-body')) return;
    ev.preventDefault?.();
    leave(); // clear() repaints the host
  }

  function listenEscape(on) {
    if (typeof document === 'undefined' || typeof document.addEventListener !== 'function') return;
    if (on) document.addEventListener('keydown', onKeydown);
    else document.removeEventListener('keydown', onKeydown);
  }

  async function deleteOne(id) {
    let fresh;
    try {
      fresh = await api.get(sessionPath(id), { fresh: true });
    } catch (e) {
      if (e instanceof ApiError && e.status === 404) return { outcome: 'skipped', reason: 'already gone' };
      return { outcome: 'failed', reason: friendlyMessage(e) };
    }
    const again = recheckRow(fresh);
    if (again) return { outcome: 'skipped', reason: again.text };
    try {
      await api.del(sessionPath(id)); // never ?force, never ?lineage / ?subtree: exactly this one row
      return { outcome: 'deleted' };
    } catch (e) {
      // 404 already gone / 409 the server's own refusal (running, held worktree, running descendant; its
      // reason is in the message) — skips, the row stays — else a failure (deleteErrorOutcome).
      return deleteErrorOutcome(e instanceof ApiError ? e : null, friendlyMessage(e));
    }
  }

  async function deleteSelected() {
    if (busy || !selected.size) return;
    const known = knownRows();
    const byId = new Map(known.map((r) => [r.sessionId, r]));
    const { toDelete, skipped } = planBatch(selected, known, skips());
    if (!toDelete.length) {
      tell(`Nothing to delete: all ${plural(skipped.length, 'selected session')} stay — `
        + `${skipped.map((s) => `${labelOf(s.row)} — ${s.text}`).join('; ')}.`, { variant: 'warning', id: PROGRESS_NOTICE_ID });
      return;
    }
    confirming = true;
    let ok;
    try {
      ok = await ask({
        title: `Delete ${plural(toDelete.length, 'session')}?`,
        body: deleteConfirmBody(toDelete, skipped),
        confirmLabel: `Delete ${toDelete.length}`,
        danger: true,
      });
    } finally {
      confirming = false;
    }
    if (!ok) return;
    busy = true;
    host.redraw();
    const total = toDelete.length;
    tell(`Deleting sessions… 0 / ${total}`, { variant: 'info', duration: 0, id: PROGRESS_NOTICE_ID });
    let deleted = new Set();
    try {
      const results = await runBatch(toDelete.map((r) => r.sessionId), deleteOne, {
        concurrency: DEFAULT_CONCURRENCY,
        onProgress: ({ done }) => {
          if (done < total) tell(`Deleting sessions… ${done} / ${total}`, { variant: 'info', duration: 0, id: PROGRESS_NOTICE_ID });
        },
      });
      const summary = batchSummary(results, skipped, (id) => (byId.has(id) ? labelOf(byId.get(id)) : id));
      tell(summary.text, { variant: summary.variant, duration: summary.duration, id: PROGRESS_NOTICE_ID });
      deleted = new Set(results.filter((r) => r.outcome === 'deleted').map((r) => r.id));
      selected = new Set();
      anchor = null;
      rules = noRules();
      changed();
    } finally {
      busy = false;
    }
    await host.afterBatch({ deleted });
  }

  // --- drawing: the pieces a host places where its layout wants them -----------------------

  function chipButton(label, pressed, onClick, extra = {}) {
    return el('button', {
      class: 'btn btn-small sm-chip' + (pressed ? ' active' : ''), type: 'button',
      'aria-pressed': pressed ? 'true' : 'false', onclick: onClick, ...extra,
    }, label);
  }

  function chipSelect(label, key, choices) {
    const select = el('select', { class: 'sm-chip-select' + (rules[key] ? ' active' : ''), 'aria-label': label, 'data-rule': key },
      el('option', { value: '' }, `${label}…`),
      choices.map((c) => el('option', { value: c.id }, `${c.label} (${c.count})`)));
    select.value = rules[key] ?? '';
    select.addEventListener('change', () => setRules({ [key]: select.value || null }));
    return select;
  }

  function chipBar(shown) {
    const choices = chipChoices(shown);
    const staleCount = shown.filter((r) => r.stale === true).length;
    return el('div', { class: 'sm-chips', role: 'group', 'aria-label': 'Select by rule' },
      el('span', { class: 'sm-chips-label muted' }, 'Select by rule:'),
      chipButton(`Stale ★ (${staleCount})`, rules.stale, () => setRules({ stale: !rules.stale }), { 'data-rule': 'stale' }),
      chipButton('Exited / killed', rules.finished, () => setRules({ finished: !rules.finished }), { 'data-rule': 'finished' }),
      OLDER_THAN_CHOICES.map((h) => chipButton(`Older than ${h < 48 ? `${h} h` : `${h / 24} d`}`, rules.olderThanHours === h,
        () => setRules({ olderThanHours: rules.olderThanHours === h ? null : h }), { 'data-rule': `older-${h}` })),
      chipSelect('By plan', 'plan', choices.plans),
      chipSelect('By role', 'role', choices.roles),
      chipSelect('Lineage', 'lineage', choices.lineages),
      // The way out sits where the mode was entered: at the chip bar's right end, beside the rule chips (Esc does the same).
      el('button', {
        class: 'btn btn-small sm-chips-done', type: 'button', 'data-action': 'leave', 'aria-keyshortcuts': 'Escape',
        title: 'Leave Select mode (Esc)', disabled: busy, onclick: leave,
      }, 'Done'),
      el('span', { class: 'field-help sm-chips-help' }, 'Chips combine (all must match) and replace the ticks; tick or untick rows by hand after. Shift-click ticks a range. Esc or Done leaves.'));
  }

  function actionStrip(shown, skipMap) {
    const n = selected.size;
    const willSkip = [...selected].filter((id) => skipMap.has(id)).length;
    return el('div', { class: 'sm-strip', role: 'toolbar', 'aria-label': 'Selected sessions' },
      el('span', { class: 'sm-strip-count', 'aria-live': 'polite' },
        `${n} selected`, willSkip ? el('span', { class: 'muted' }, ` · ${willSkip} will be skipped`) : null),
      el('button', {
        class: 'btn btn-small btn-danger sm-strip-delete', type: 'button', disabled: busy || n === 0,
        onclick: () => { deleteSelected(); },
      }, busy ? 'Deleting…' : 'Delete'),
      el('button', { class: 'btn btn-small sm-strip-clear', type: 'button', disabled: busy || (n === 0 && !anyRuleActive(rules)), onclick: clear }, 'Clear'),
      el('button', { class: 'btn btn-small sm-strip-done', type: 'button', 'data-action': 'leave', title: 'Leave Select mode (Esc)', disabled: busy, onclick: leave }, 'Done'),
      el('span', { class: 'muted sm-strip-scope' }, `${shown.length} in view`));
  }

  /** One row's checkbox; a plain click toggles, a shift-click ticks the range from the anchor. */
  function box(row, { extraClass = '' } = {}) {
    const input = el('input', {
      type: 'checkbox', class: 'sm-row-box' + (extraClass ? ` ${extraClass}` : ''),
      'aria-label': `Select ${labelOf(row)}`, 'data-session-id': row.sessionId, disabled: busy,
    });
    input.checked = selected.has(row.sessionId);
    // click, not change: only the click carries shiftKey.
    input.addEventListener('click', (ev) => {
      const next = applyClick({ selected, orderedIds: orderedIds(), anchor, id: row.sessionId, checked: input.checked, shift: Boolean(ev.shiftKey) });
      selected = next.selected;
      anchor = next.anchor;
      changed();
      host.redraw();
    });
    return input;
  }

  /**
   * A GROUP's checkbox (a chart-node header of the Agent sessions table): it ticks exactly `ids`.
   * Checked when every id is ticked, mixed when some are; a click on an all-ticked group unticks its ids, otherwise ticks
   * them all. Nothing else changes: the other ticks, the rule chips (a chip still REPLACES the ticks), the skip prediction
   * and the batch are the row boxes' own, so a header tick and ticking the same rows one by one end in the same selection.
   * The anchor is dropped (a group is not a row a shift-click range could start from).
   */
  function groupBox(ids, { label = 'Select these sessions', extraClass = '' } = {}) {
    const list = [...new Set(Array.isArray(ids) ? ids : [])];
    const on = list.filter((id) => selected.has(id)).length;
    const input = el('input', {
      type: 'checkbox', class: 'sm-group-box' + (extraClass ? ` ${extraClass}` : ''),
      'aria-label': label, disabled: busy || list.length === 0,
    });
    input.checked = list.length > 0 && on === list.length;
    input.indeterminate = on > 0 && on < list.length;
    input.addEventListener('click', () => {
      const tick = !(list.length > 0 && list.every((id) => selected.has(id)));
      const next = new Set(selected);
      for (const id of list) { if (tick) next.add(id); else next.delete(id); }
      selected = next;
      anchor = null;
      changed();
      host.redraw();
    });
    return input;
  }

  /** The line under the chips when the worktree state is loading or could not be read (or null). */
  function skipNote() {
    if (!selecting) return null;
    if (skipInputs?.note) return el('p', { class: 'notice notice-warning sm-skip-note' }, skipInputs.note);
    if (!skipInputs) return el('p', { class: 'muted sm-skip-note' }, 'Checking worktrees…');
    return null;
  }

  return {
    enter, leave, detach, clear, setRules, prune, loadSkipInputs, deleteSelected, deleteOne, onKeydown,
    skips, chipBar, actionStrip, box, groupBox, skipNote,
    isSelected: (id) => selected.has(id),
    get selecting() { return selecting; },
    get busy() { return busy; },
    get selected() { return selected; },
    get rules() { return rules; },
    get skipInputs() { return skipInputs; },
  };
}
