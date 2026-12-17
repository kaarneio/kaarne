// SPDX-License-Identifier: AGPL-3.0-or-later
// The "Pinned tasks" panel: the right rail's second panel (a lead tenant after Needs you), on
// every page that has a rail. It draws the caller's pins as the board's own row and card (workTaskRows.js railTaskList), newest
// pin on top, one card open at a time. Nothing here is a second card.
//
//   data      taskPinStore.js: the caller's pins, one read at boot and one every 30 s while the page is visible, and one at once
//             when a pin or unpin settles in a sibling store (the board's, a plan page's) or here. Each read's
//             tasks go into taskStore.js, so a task the rail changes reaches an open Tasks board or plan page, and the reverse:
//             the rail repaints when the store holds a newer row of a pinned task. Who is on a task comes from sessionStore.js.
//   scope     the panel follows the scope as Notifications and Threads do: the pins of the workspace in force are drawn; the
//             header counts the ones the scope hides ("3 · only you see them · 2 in other workspaces"). A repo scope shows its whole
//             workspace: a task row carries no repo of its own to cut by here (as a thread or a notification does not).
//   header    closed, it says "3 · only you see them"; nothing pinned, "nothing pinned"; an older daemon (no pin list), "not available".
//   states    nothing pinned: the panel stays, one quiet line that says where the pin is. The list missing: one line that says so.
//   writes    a status, priority or variant change in the card PATCHes as on the board (the status control by itself, then the pins are
//             read again); the PATCH row goes into the task store. Unpin is the row's pin and the card's Pinned button (one toggle).
//   variants  a task's "launch as" choices are read from the workspace's role policies only when a card that carries the field opens.
//   opening   the panel never opens by itself: no autoExpand is asked for, ever.
//   changed   the strip's number is how many of the pins the panel DRAWS in the current scope have an
//             updated_at newer than the last time this browser showed that task: one seen-map key (SEEN_KEY, ui/prefs.js seenMap) that
//             holds one stamp per pinned task. A stamp is the task's own updated_at as last shown, never this browser's clock, so a
//             skewed clock cannot hide or invent a change. Opening the panel marks seen only the pins it drew in that open: a pin the
//             scope hides keeps its state and counts from the moment it is in scope. A fresh pin is not a change (a task with no stamp
//             yet, in a browser that never looked or in an older state, gets its first stamp = its updated_at, and a row counts only
//             when it also changed after it was pinned). The stamp of a task that is no longer pinned is dropped, so the key stays
//             bounded - only once the server's own pin list lacks it (an unpin in flight, or refused, keeps it). The rows that had changed when a pin is first drawn in an opening carry the unread edge until the panel closes;
//             a change that arrives for a row already visible gets neither edge nor count.
//
// createPinnedTasks() takes its stores as arguments and its rail API through bindRail() (the test drives it without a rail). The module
// imports no rail module: boot hands quickChatTenant's updateBadge in through init(). A scope move re-cuts through scopeChanged().

import { api } from '../api.js';
import { el, replace, icon } from '../dom.js';
import { notify } from '../ui/notices.js';
import { storedScope } from '../ui/scope.js';
import { seenMap, writeKey } from '../ui/prefs.js';
import { inScopeWorkspace, scopeKey } from '../ui/scopeRows.js';
import { tabPinStore } from '../taskPinStore.js';
import { merge as storeMerge, get as storeGet, subscribe as storeSubscribe } from '../taskStore.js';
import * as sessionStore from '../sessionStore.js';
import { railTaskList, newRowsUi } from './workTaskRows.js';
import { supportsPreferredVariant, loadPreferredVariantOptions } from './taskPreferredVariant.js';
import { taskSessionRows, toStoreRow, fromStoreRow, rowsOf, pinsOf } from './workTasks.js';

export const TENANT_ID = 'pinned-tasks';
export const LABEL = 'Pinned tasks';
export const NOTHING_PINNED = 'Nothing pinned. The pin at the end of a task’s row on the Tasks board puts it here.';
export const NOTHING_HERE = 'Nothing pinned in this workspace.';
export const NOT_AVAILABLE = 'Pinned tasks are not available on this server yet. Update the server and they appear here.';
export const LOADING = 'Loading pinned tasks…';

// The one seen-map key (this browser's): task id -> the updated_at (ISO) of that task as the panel last showed it.
export const SEEN_KEY = 'kaarne.pinnedTasks.seen';

// "2 in other workspaces" (one: "1 in another workspace").
export const hiddenWords = (n) => (n === 1 ? '1 in another workspace' : `${n} in other workspaces`);

// The closed header's words. `null` before the first read lands (the header is then the label alone).
export function summaryText({ loaded, available, shown, hidden }) {
  if (!loaded) return null;
  if (!available) return 'not available';
  if (shown === 0) return hidden > 0 ? `nothing pinned here · ${hiddenWords(hidden)}` : 'nothing pinned';
  return `${shown} · only you see them${hidden > 0 ? ` · ${hiddenWords(hidden)}` : ''}`;
}

// The pins of a store snapshot as { pin, task } in the store's order (newest first). The task is the task store's row when it holds one
// (every read puts its rows there, so it is never older than the pin's own), else the row the pin carries.
export function pinRows(snap, getRow = storeGet) {
  const out = [];
  for (const pin of snap?.pins ?? []) {
    const row = getRow(pin.taskId);
    const task = row ? fromStoreRow(row) : pin.task;
    if (task && task.task_id) out.push({ pin, task });
  }
  return out;
}

// The rows the scope shows and how many it hides (a task of another workspace). A task with no workspace is in every scope.
export function cutToScope(rows, scope) {
  const shown = rows.filter((r) => inScopeWorkspace(scope, r.task.workspace_id));
  return { shown, hidden: rows.length - shown.length };
}

// The set the card's "blocks / blocked by" lines and the status control's edge check read (the board hands in the workspace's whole set;
// the rail has the pinned tasks only). Each pin names its blockers ({ task_id, title }): one stub row per blocker that is not itself a
// pinned task, carrying the blocks link, so the edge is drawn at this end exactly as on the board.
export function edgeRows(rows, getRow = storeGet) {
  const have = new Set(rows.map((r) => r.task.task_id));
  const out = rows.map((r) => ({ ...r.task })); // copies: a link added below never reaches the row the list draws
  for (const { pin, task } of rows) {
    for (const b of pin.blockedBy ?? []) {
      if (!b?.task_id) continue;
      const links = [{ relation: 'blocks', target_kind: 'task', target_id: task.task_id }];
      if (have.has(b.task_id)) {
        const owner = out.find((t) => t.task_id === b.task_id);
        if (owner && !(owner.links ?? []).some((l) => l.relation === 'blocks' && l.target_id === task.task_id)) {
          owner.links = [...(owner.links ?? []), ...links];
        }
        continue;
      }
      out.push({ task_id: b.task_id, title: b.title ?? b.task_id, status: getRow(b.task_id)?.status ?? 'pending', links });
      have.add(b.task_id);
    }
  }
  return out;
}

// A stamp as milliseconds; NaN for nothing or something that is not a time. The API's "YYYY-MM-DD HH:MM:SS" (no zone) is UTC.
export function stampMs(value) {
  if (!value) return NaN;
  const s = String(value);
  return Date.parse(/(?:Z|[+-]\d\d:?\d\d)$/i.test(s) ? s : `${s.replace(' ', 'T')}Z`);
}

// The pins of `rows` that changed since this browser last showed them: the task's updated_at is newer than ITS stamp (`seenOf(taskId)`, ms,
// NaN = no stamp = nothing to compare, not a change), and newer than the pin itself (a fresh pin of an old task is not a change).
export function changedRows(rows, seenOf) {
  return rows.filter(({ pin, task }) => {
    const since = seenOf(task.task_id);
    const u = stampMs(task.updated_at);
    if (!Number.isFinite(since) || !Number.isFinite(u) || u <= since) return false;
    const pinned = stampMs(pin?.pinnedAt);
    return !Number.isFinite(pinned) || u > pinned;
  });
}

// The unread edge: every drawn row of a changed task gets the class, data-unread and an accent bar on its inner left edge (the row's own
// left border stays the state colour). A card open in a row's place is not a row and is left alone.
export function markUnread(list, ids) {
  if (!ids.size || !list?.querySelectorAll) return list;
  for (const row of list.querySelectorAll('.ppr-rrow')) {
    if (!ids.has(row.getAttribute('data-task-id'))) continue;
    row.classList.add('ppr-unread');
    row.setAttribute('data-unread', 'true');
    row.style.boxShadow = 'inset 3px 0 0 var(--accent)';
  }
  return list;
}

// What the body draws, as a string: a repaint is skipped when nothing it shows has changed (a poll that brings the same pins must not
// rebuild an open card under the reader).
export function signature({ snap, rows, hidden, scope, sessionsSig, variantsSig, admin, unread = [] }) {
  return JSON.stringify([
    snap.loaded, snap.available, snap.notice ?? null, scope, hidden, sessionsSig, variantsSig, admin, [...unread].sort(),
    rows.map(({ pin, task }) => [
      pin.taskId, pin.pending ? 1 : 0, task.updated_at, task.status, task.priority, task.title, task.plan_id, task.workspace_id,
      pin.plan?.title ?? null, pin.change?.status ?? null, pin.change?.createdAt ?? null, (pin.blockedBy ?? []).map((b) => b.task_id),
    ]),
  ]);
}

// ui.open of the rail's list is a Set that says when a card opens (the list adds the id, then draws the card).
class OpenSet extends Set {
  constructor(onOpen) { super(); this.onOpen = onOpen; }
  add(id) { super.add(id); try { this.onOpen?.(id); } catch { /* a failed read of the choices must not stop the card */ } return this; }
}

// The strip's glyph when the rail is collapsed (dom.js has no pin; the flag is the nearest "marked task"). No DOM, no glyph.
function stripIcon() {
  try { return typeof document === 'undefined' ? undefined : icon('flag'); } catch { return undefined; }
}

// Until bindRail() the rail answers nothing: a header line has nowhere to go.
const NO_RAIL = Object.freeze({ updateBadge() {} });

export function createPinnedTasks({
  pinStore = null, // the caller's pins (taskPinStore.js); null = built at start() with the task store as its merge
  tasks = { get: storeGet, subscribe: storeSubscribe, merge: storeMerge },
  sessions = sessionStore,
  http = api,
  getScope = () => storedScope(),
  isAdmin = () => false,
  now = () => new Date(),
  seen = seenMap(SEEN_KEY), // this browser's "last looked" stamp (ui/prefs.js); a test may hand in a stand-in
} = {}) {
  let rail = NO_RAIL;
  let store = pinStore;
  let built = false; // the store is the tab's own (built at start()), not one a test handed in
  let snap = { pins: [], loaded: false, available: true, notice: null };
  let container = null; // the panel body while mounted
  let started = false;
  let drawn = new Set(); // ids of the pins this opening has drawn so far (a scope move draws more)
  let edge = new Set(); // ids of the drawn tasks that had changed when they were first drawn: they carry the unread edge until the panel closes
  let paintedScope = null; // scopeKey() of the scope the panel was last cut with
  let settled = null; // ids of the pins the server's last pin list held (the settled list); null = not known (no read seen, or an injected store)
  const variantOptions = new Map(); // workspace slug -> options[]; filled when a card that carries the field opens
  const variantsAsked = new Set(); // workspaces asked for (one read each)
  let variantsSig = 0;
  const ui = newRowsUi();
  ui.open = new OpenSet((id) => wantVariants(id));
  const unsubscribers = [];

  const scopeNow = () => getScope() ?? null;
  const derive = () => {
    const rows = pinRows(snap, tasks.get);
    return { rows, ...cutToScope(rows, scopeNow()) };
  };
  const sessionsOf = (ids) => taskSessionRows(sessions.getRows?.() ?? [], ids);
  const sessionsSignature = (list) => list.map((r) => `${r.sessionId}:${r.origin.id}:${r.status}:${r.needsInput ? 1 : 0}`).sort().join('|');

  function summary() {
    const d = derive();
    return summaryText({ loaded: snap.loaded, available: snap.available, shown: d.shown.length, hidden: d.hidden });
  }

  // ---- the strip's number ----
  const allRows = () => pinRows(snap, tasks.get);
  // The stamps as { taskId: ms }; a map that is not an object, or a stamp that is not a time, is no stamp.
  function stamps() {
    const raw = seen.load();
    const out = new Map();
    if (raw && typeof raw === 'object' && !Array.isArray(raw)) {
      for (const [id, v] of Object.entries(raw)) { const t = stampMs(v); if (Number.isFinite(t)) out.set(id, t); }
    }
    return out;
  }
  // Brings the stored stamps in line with the pins: a stamp of a task the server no longer holds pinned is dropped (the key stays bounded),
  // and a pinned task with no stamp gets its first one, its own updated_at (a fresh pin, or a browser that never looked: not a change). A
  // stamp is never moved here. Nothing is done before the pins were read (an empty list then would drop every stamp).
  // A stamp is dropped only when its task is absent from the SETTLED list (the server's last answer, `settled`) and from the snapshot:
  // the snapshot alone is optimistic (taskPinStore hides a row while its unpin is in flight and brings it back when the unpin is refused),
  // so dropping on it would re-baseline a refused unpin's unseen change. No settled list known (an injected store): nothing is dropped.
  function sync() {
    if (!snap.loaded || !snap.available) return;
    const have = stamps();
    if (settled) {
      const shown = new Set(snap.pins.map((p) => String(p.taskId)));
      const keep = {};
      for (const [id, t] of have) if (settled.has(id) || shown.has(id)) keep[id] = new Date(t).toISOString();
      const stored = seen.load();
      if (stored && typeof stored === 'object' && Object.keys(stored).length !== Object.keys(keep).length) {
        try { writeKey(SEEN_KEY, JSON.stringify(keep)); } catch { /* storage full/disabled: the key just stays as it was */ }
      }
    }
    for (const { task } of allRows()) {
      const u = stampMs(task.updated_at);
      if (!have.has(task.task_id) && Number.isFinite(u)) seen.markSeen(task.task_id, new Date(u).toISOString());
    }
  }
  // The pins the panel draws now are looked at: each one's stamp moves up to its updated_at (never down). A pin the scope hides is left alone.
  function markDrawn(rows) {
    const have = stamps();
    for (const { task } of rows) {
      const u = stampMs(task.updated_at);
      if (Number.isFinite(u) && !(u <= have.get(task.task_id))) seen.markSeen(task.task_id, new Date(u).toISOString());
    }
  }
  // How many of the drawn pins (the current scope's) changed since this browser last showed them. Open, the panel is being looked at: 0.
  function changedCount() {
    if (!snap.loaded || !snap.available || container) return 0;
    const have = stamps();
    return changedRows(derive().shown, (id) => have.get(id) ?? NaN).length;
  }
  // The panel is open: a row drawn for the first time in this opening that had changed since it was last shown carries the unread edge until
  // the panel closes; then every drawn row is marked seen. A change that arrives for a row already drawn is marked silently (no edge).
  function look() {
    if (!container || !snap.loaded || !snap.available) return;
    const shown = derive().shown;
    const have = stamps();
    const fresh = shown.filter((r) => !drawn.has(r.task.task_id));
    for (const r of changedRows(fresh, (id) => have.get(id) ?? NaN)) edge.add(r.task.task_id);
    for (const r of fresh) drawn.add(r.task.task_id);
    markDrawn(shown);
  }

  // The rail repaints a header line only when told; the badge it is given is the changed count (0 draws none) and re-reads summary().
  function tellRail() { rail.updateBadge(TENANT_ID, changedCount()); }

  // ---- the card's variant choices: read only when a card that needs them opens ----
  function wantVariants(id) {
    if (!isAdmin()) return;
    const hit = derive().shown.find((r) => r.task.task_id === id);
    if (!hit || !supportsPreferredVariant(hit.task)) return;
    const slug = hit.task.workspace_id;
    if (!slug || variantsAsked.has(slug)) return;
    variantsAsked.add(slug);
    loadPreferredVariantOptions([hit.task], (s) => http.get(`/api/workspaces/${encodeURIComponent(s)}/role-policies`))
      .then((got) => {
        for (const [k, v] of got) variantOptions.set(k, v);
        if (got.size === 0) variantsAsked.delete(slug); // a failed read may be tried again at the next opening
        variantsSig += 1;
        repaint();
      })
      .catch(() => variantsAsked.delete(slug));
  }

  // ---- the writes a card makes besides its status control (which PATCHes by itself, then calls refresh) ----
  const refresh = async () => { await store?.refresh({ force: true }); };
  const tellTasks = (list) => { if (list.length) tasks.merge(list.map(toStoreRow)); };
  const actions = {
    async setPriority(task, next) {
      tellTasks(rowsOf(await http.patch(`/api/work/tasks/${encodeURIComponent(task.task_id)}`, { priority: next })));
      notify(`Task priority set to ${next}.`, { variant: 'success', id: 'task-save' });
      await refresh();
    },
    async patchTask(task, body) {
      tellTasks(rowsOf(await http.patch(`/api/work/tasks/${encodeURIComponent(task.task_id)}`, body)));
      notify('Task saved.', { variant: 'success', id: 'task-save' });
      await refresh();
    },
  };

  function quiet(line, cls = '') {
    return el('div', { class: `pt-body pt-quiet${cls}` }, el('p', { class: 'pt-line muted small' }, line));
  }

  function body() {
    const d = derive();
    if (!snap.loaded) return quiet(LOADING);
    if (!snap.available) return quiet(NOT_AVAILABLE);
    // The task a card is open on left the list (unpinned, or the scope moved): its id does not stay in the set.
    const ids = new Set(d.shown.map((r) => r.task.task_id));
    for (const id of [...ui.open]) if (!ids.has(id)) ui.open.delete(id);
    const hiddenLine = d.hidden > 0
      ? el('p', { class: 'pt-hidden muted small' }, `${d.hidden} more pinned ${d.hidden === 1 ? 'in another workspace' : 'in other workspaces'}.`)
      : null;
    const notice = snap.notice ? el('p', { class: 'pt-notice small', role: 'status' }, snap.notice) : null;
    if (d.shown.length === 0) {
      return el('div', { class: 'pt-body pt-quiet' }, notice, el('p', { class: 'pt-line muted small' }, d.hidden > 0 ? NOTHING_HERE : NOTHING_PINNED), hiddenLine);
    }
    const taskRowsList = d.shown.map((r) => r.task);
    const planById = new Map();
    for (const { pin } of d.shown) if (pin.plan?.plan_id) planById.set(pin.plan.plan_id, pin.plan);
    const idSet = new Set(taskRowsList.map((t) => t.task_id));
    const list = railTaskList({
      tasks: taskRowsList,
      edgeTasks: edgeRows(d.shown, tasks.get),
      planById,
      goalById: new Map(),
      refresh,
      isAdmin: isAdmin(),
      variantOptions,
      questions: [],
      sessions: sessionsOf(idSet),
      changes: d.shown.map((r) => r.pin.change).filter(Boolean),
      ui,
      now: now(),
      actions,
      pins: pinsOf(store),
    });
    return el('div', { class: 'pt-body' }, notice, markUnread(list, edge), hiddenLine);
  }

  function currentSignature() {
    const d = derive();
    const idSet = new Set(d.shown.map((r) => r.task.task_id));
    return signature({
      snap, rows: d.shown, hidden: d.hidden, scope: scopeKey(scopeNow()),
      sessionsSig: sessionsSignature(sessionsOf(idSet)), variantsSig, admin: isAdmin(), unread: edge,
    });
  }

  function repaint() {
    if (!container) return;
    const sig = currentSignature();
    if (container.dataset.sig === sig) return;
    container.dataset.sig = sig;
    const top = container.scrollTop;
    replace(container, body());
    if (top) container.scrollTop = top;
  }

  function changed() {
    paintedScope = scopeKey(scopeNow());
    sync();
    look();
    tellRail();
    repaint();
  }

  function onPins(next) {
    snap = next ?? snap;
    changed();
  }

  // A pinned task changed in the task store (a PATCH on the board, the plan page or here, or a pin read that brought a newer row).
  function onTasks(ids) {
    if (!snap.pins.length) return;
    const mine = new Set(snap.pins.map((p) => p.taskId));
    if (!ids.some((id) => mine.has(String(id)))) return;
    changed();
  }

  // The scope moved (app.js route()): re-cut the pins and the header; nothing arrives by this.
  function scopeChanged() {
    if (scopeKey(scopeNow()) === paintedScope) return;
    changed();
  }

  function tenantDef() {
    return {
      id: TENANT_ID,
      label: LABEL,
      icon: stripIcon(),
      fit: true,
      summary,
      mount(node) {
        container = node;
        container.dataset.sig = '';
        drawn = new Set();
        edge = new Set();
        sync();
        look();
        tellRail();
        repaint();
        return { unmount() { container = null; drawn = new Set(); edge = new Set(); tellRail(); } };
      },
    };
  }

  // The feeds attach here and stay: the closed header counts the pins, so the one read at boot and the 30 s read do not wait for the panel
  // to open. The rail must already be mounted (quickChatTenant.init) so that updateBadge has a rail to answer.
  function start() {
    if (started) return;
    started = true;
    // The tab's one pin store (taskPinStore.js tabPinStore): the plan page and the Tasks board take the same one. Its pin list answers
    // are the settled list a stamp is dropped against (an injected store reports none: nothing it hides may drop a stamp).
    if (!store) { store = tabPinStore({ http, merge: (rows) => tasks.merge(rows.map(toStoreRow)) }); built = true; }
    if (built) unsubscribers.push(store.onList((pins) => { settled = new Set(pins.map((p) => String(p?.taskId))); }));
    unsubscribers.push(tasks.subscribe(onTasks));
    unsubscribers.push(sessions.subscribe(() => repaint()));
    unsubscribers.push(store.subscribe(onPins));
  }

  function stop() {
    for (const u of unsubscribers.splice(0)) { try { u(); } catch { /* already gone */ } }
    started = false;
  }

  function bindRail(api2) { rail = api2 ?? NO_RAIL; }

  return {
    tenantDef, bindRail, start, stop, scopeChanged, summary, changedCount,
    _ui: ui, _derive: derive, _snapshot: () => snap, _store: () => store, _variants: () => variantOptions,
  };
}

const panel = createPinnedTasks({ isAdmin: () => adminGetter() });
let adminGetter = () => false;

// The lead tenant definition for quickChatTenant.init({ lead: [...] }), after Needs you.
export function tenantDef() { return panel.tenantDef(); }

// Called once in boot, after quickChatTenant.init(): the rail's own updateBadge, and whether the viewer is an admin (the card's priority
// and variant controls are an admin's, as on the board).
export function init({ updateBadge, isAdmin } = {}) {
  if (typeof isAdmin === 'function') adminGetter = isAdmin;
  panel.bindRail({ updateBadge });
  panel.start();
}

// Called by app.js route() beside the other tenants' scopeChanged().
export function scopeChanged() { panel.scopeChanged(); }
